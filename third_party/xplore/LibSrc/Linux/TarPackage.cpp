//----------------------------
// X-plore Linux backend - tar / gz / tgz archives.
//
// A C_zip_package (the interface the file browser uses for zip and rar) over
//   .tar            index of the 512-byte headers, files are read in place
//   .tar.gz, .tgz   the same, through zlib; a file is inflated into memory when it is opened
//   .gz             one entry: the compressed file, named like the archive without ".gz"
// Names are shown with '\' separators and no leading slash; entries with ".." in the path are
// dropped (so "Extract" can't write outside the chosen folder). Directories are implied by the
// file names, as for zip. Links, devices and other special entries are skipped.
// GNU long names ('L') and pax headers ('x': path, size) are understood.
//----------------------------

#include <Util.h>
#include <Cstr.h>
#include <C_file.h>
#include <C_vector.h>
#include <TimeDate.h>
#include <ZipRead.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>

C_zip_package *CreateTarPackage(const wchar *fname);
C_zip_package *CreateTarPackage(C_file *fp, bool take_ownership, const wchar *name_hint);

namespace{

const dword MAX_MEM_FILE = 96*1024*1024;     //largest entry inflated into memory
const dword NAME_MAX_LEN = 4096;

//----------------------------
// UTF-8 -> UTF-16 with '/' -> '\', leading "./" and "/" removed; false if the name is unusable.

bool MakeName(const char *u, Cstr_w &out){
   while(u[0]=='/' || (u[0]=='.' && u[1]=='/'))
      u += (u[0]=='/') ? 1 : 2;
   wchar buf[NAME_MAX_LEN+1];
   dword o = 0;
   const unsigned char *p = (const unsigned char*)u;
   int comp_len = 0, comp_dots = 0;
   while(*p && o<NAME_MAX_LEN-2){
      unsigned c = *p++;
      if(c>=0x80){
         int extra = c>=0xf0 ? 3 : c>=0xe0 ? 2 : c>=0xc0 ? 1 : 0;
         c = c>=0xf0 ? (c&7) : c>=0xe0 ? (c&15) : c>=0xc0 ? (c&31) : 0xfffd;
         while(extra-- && (*p&0xc0)==0x80)
            c = (c<<6) | (*p++&0x3f);
      }
      if(c=='/' || c=='\\'){
         if(comp_len && comp_len==comp_dots && comp_len==2)
            return false;                       //".." component
         comp_len = comp_dots = 0;
         if(o && buf[o-1]!='\\')
            buf[o++] = '\\';
         continue;
      }
      ++comp_len;
      if(c=='.')
         ++comp_dots;
      if(c>=0x10000){
         c -= 0x10000;
         buf[o++] = wchar(0xd800 + (c>>10));
         buf[o++] = wchar(0xdc00 + (c&0x3ff));
      }else
         buf[o++] = wchar(c);
   }
   if(comp_len==2 && comp_dots==2)
      return false;
   while(o && buf[o-1]=='\\')
      --o;
   if(!o)
      return false;
   buf[o] = 0;
   out = buf;
   return true;
}

//----------------------------
// Sequential reader of the (decompressed) tar stream.

class C_ustream{
   C_file *f;
   bool gz;
   z_stream zs;
   bool zs_ok;
   byte in[16384];
   dword pos;                    //position in the uncompressed stream
   bool eof;

   bool FillIn(){
      dword left = f->GetFileSize() - f->Tell();
      if(!left)
         return false;
      dword n = left < sizeof(in) ? left : sizeof(in);
      if(!f->Read(in, n))
         return false;
      zs.next_in = in;
      zs.avail_in = n;
      return true;
   }
public:
   C_ustream(C_file *_f, bool _gz): f(_f), gz(_gz), zs_ok(false), pos(0), eof(false){
      memset(&zs, 0, sizeof(zs));
   }
   ~C_ustream(){ End(); }
   void End(){
      if(zs_ok){
         inflateEnd(&zs);
         zs_ok = false;
      }
   }
   bool Reset(){
      End();
      pos = 0;
      eof = false;
      if(!f->Seek(0))
         return false;
      if(gz){
         memset(&zs, 0, sizeof(zs));
         if(inflateInit2(&zs, 16+MAX_WBITS)!=Z_OK)
            return false;
         zs_ok = true;
      }
      return true;
   }
   dword Pos() const{ return pos; }

//----------------------------
// Read exactly len bytes (len==0 is fine); false at the end of the data.
   bool Read(void *mem, dword len){
      byte *dst = (byte*)mem;
      if(!gz){
         if(len > f->GetFileSize() - f->Tell())
            return false;
         if(len && !f->Read(dst, len))
            return false;
         pos += len;
         return true;
      }
      byte scratch[4096];
      while(len){
         dword chunk = dst ? len : (len<sizeof(scratch) ? len : sizeof(scratch));
         byte *d = dst ? dst : scratch;
         zs.next_out = d;
         zs.avail_out = chunk;
         while(zs.avail_out){
            if(!zs.avail_in && !FillIn())
               return false;
            int r = inflate(&zs, Z_NO_FLUSH);
            if(r==Z_STREAM_END){
               if(zs.avail_out)
                  return false;
               break;
            }
            if(r!=Z_OK && r!=Z_BUF_ERROR)
               return false;
            if(r==Z_BUF_ERROR && !zs.avail_in && f->Tell()>=f->GetFileSize())
               return false;
         }
         dword got = chunk - zs.avail_out;
         if(dst)
            dst += got;
         len -= got;
         pos += got;
      }
      return true;
   }
   bool Skip(dword len){
      if(!gz){
         if(len > f->GetFileSize() - f->Tell())
            return false;
         if(!f->Seek(f->Tell()+len))
            return false;
         pos += len;
         return true;
      }
      return Read(NULL, len);
   }
};

//----------------------------
// tar header helpers

dword Octal(const byte *p, int n, bool &ok){
   ok = true;
   if(p[0]&0x80){                          //base-256 (GNU, for big values)
      unsigned long long v = p[0]&0x7f;
      for(int i=1; i<n; i++)
         v = (v<<8) | p[i];
      if(v>0xffffffffull){ ok = false; return 0; }
      return dword(v);
   }
   int i = 0;
   while(i<n && p[i]==' ')
      ++i;
   unsigned long long v = 0;
   for(; i<n && p[i]>='0' && p[i]<='7'; i++){
      v = v*8 + (p[i]-'0');
      if(v>0xffffffffull){ ok = false; return 0; }
   }
   return dword(v);
}

bool HeaderValid(const byte *h){
   bool ok;
   dword stored = Octal(h+148, 8, ok);
   dword su = 0;
   int ss = 0;
   for(int i=0; i<512; i++){
      byte b = (i>=148 && i<156) ? ' ' : h[i];
      su += b;
      ss += (signed char)b;
   }
   return ok && (stored==su || stored==dword(ss));
}

}//anon

//----------------------------

class C_tar_package: public C_zip_package{
public:
   struct S_entry{
      Cstr_w name;
      dword size;
      dword data_pos;           //offset in the uncompressed stream
      dword mtime;              //unix time, 0 = unknown
   };
   C_vector<S_entry> entries;
   Cstr_w filename;
   C_file *src;
   bool own_src;
   bool gz;
   bool single_gz;             //plain .gz: one entry, not a tar

   C_tar_package(): src(NULL), own_src(false), gz(false), single_gz(false){}
   ~C_tar_package(){
      if(own_src)
         delete src;
   }

   virtual E_TYPE GetArchiveType() const{ return TYPE_TAR; }
   virtual const wchar *GetFileName() const{ return filename; }
   virtual dword NumFiles() const{ return entries.size(); }

   virtual void *GetFirstEntry(const wchar *&name, dword &length) const{
      if(!entries.size())
         return NULL;
      name = entries[0].name;
      length = entries[0].size;
      return (void*)(size_t)1;
   }
   virtual void *GetNextEntry(void *handle, const wchar *&name, dword &length) const{
      size_t i = (size_t)handle;                 //index of the next entry (handle is index+1)
      if(i>=(size_t)entries.size())
         return NULL;
      name = entries[i].name;
      length = entries[i].size;
      return (void*)(i+1);
   }
   int Find(const wchar *name) const{
      for(int i=entries.size(); i--; )
         if(!StrCmp(entries[i].name, name))
            return i;
      return -1;
   }
   virtual bool GetFileWriteTime(const wchar *filename, S_date_time &td) const{
      int i = Find(filename);
      if(i==-1 || entries[i].mtime < 315532800u)
         return false;
      td.SetFromSeconds(entries[i].mtime - 315532800u);
      return true;
   }
   virtual C_file *OpenFile(const wchar *fname) const;

   bool Construct(const wchar *name_hint);
   bool BuildIndex(C_ustream &st);
};

//----------------------------

namespace{

class C_mem_file: public C_file::C_file_base{
   byte *buf;
   dword size, pos;
public:
   C_mem_file(byte *b, dword s): buf(b), size(s), pos(0){}
   ~C_mem_file(){ free(buf); }
   virtual C_file::E_FILE_MODE GetMode() const{ return C_file::FILE_READ; }
   virtual bool Read(void *mem, dword len){
      if(len > size-pos)
         return false;
      memcpy(mem, buf+pos, len);
      pos += len;
      return true;
   }
   virtual bool ReadByte(byte &b){
      if(pos>=size) return false;
      b = buf[pos++];
      return true;
   }
   virtual bool IsEof() const{ return pos>=size; }
   virtual dword GetFileSize() const{ return size; }
   virtual dword GetCurrPos() const{ return pos; }
   virtual bool SetPos(dword p){
      if(p>size) return false;
      pos = p;
      return true;
   }
};

                              //a file inside an uncompressed tar: reads in place from the archive file
class C_region_file: public C_file::C_file_base{
   const C_tar_package *pkg;
   dword base, size, pos;
public:
   C_region_file(const C_tar_package *p, dword b, dword s): pkg(p), base(b), size(s), pos(0){
      ((C_tar_package*)pkg)->AddRef();
   }
   ~C_region_file(){ ((C_tar_package*)pkg)->Release(); }
   virtual C_file::E_FILE_MODE GetMode() const{ return C_file::FILE_READ; }
   virtual bool Read(void *mem, dword len){
      if(len > size-pos)
         return false;
      if(len && (!pkg->src->Seek(base+pos) || !pkg->src->Read(mem, len)))
         return false;
      pos += len;
      return true;
   }
   virtual bool ReadByte(byte &b){ return Read(&b, 1); }
   virtual bool IsEof() const{ return pos>=size; }
   virtual dword GetFileSize() const{ return size; }
   virtual dword GetCurrPos() const{ return pos; }
   virtual bool SetPos(dword p){
      if(p>size) return false;
      pos = p;
      return true;
   }
};

class C_file_tar: public C_file{
public:
   void Set(C_file_base *b){ Close(); imp = b; }
};

}//anon

//----------------------------

C_file *C_tar_package::OpenFile(const wchar *fname) const{

   int i = Find(fname);
   if(i==-1)
      return NULL;
   const S_entry &e = entries[i];
   C_file_tar *f = new(true) C_file_tar;
   if(!gz){
      f->Set(new C_region_file(this, e.data_pos, e.size));
      return f;
   }
                              //compressed: inflate up to the entry and keep it in memory
   if(e.size > MAX_MEM_FILE){
      delete f;
      return NULL;
   }
   byte *buf = (byte*)malloc(e.size ? e.size : 1);
   C_ustream st(src, true);
   if(!buf || !st.Reset() || !st.Skip(e.data_pos) || !st.Read(buf, e.size)){
      free(buf);
      delete f;
      return NULL;
   }
   f->Set(new C_mem_file(buf, e.size));
   return f;
}

//----------------------------

bool C_tar_package::BuildIndex(C_ustream &st){

   if(!st.Reset())
      return false;
   Cstr_w long_name;
   bool have_long = false;
   Cstr_w pax_name;
   bool have_pax = false;
   dword pax_size = 0;
   bool have_pax_size = false;
   int zero_blocks = 0;
   for(;;){
      byte h[512];
      if(!st.Read(h, 512))
         break;
      bool all_zero = true;
      for(int i=0; i<512; i++)
         if(h[i]){ all_zero = false; break; }
      if(all_zero){
         if(++zero_blocks>=2)
            break;
         continue;
      }
      zero_blocks = 0;
      if(!HeaderValid(h))
         return entries.size()!=0;            //not a tar at all, or damaged after some entries
      bool ok;
      dword size = Octal(h+124, 12, ok);
      if(have_pax_size){ size = pax_size; ok = true; }
      if(!ok){
         have_long = have_pax = have_pax_size = false;
         return entries.size()!=0;
      }
      const char type = (char)h[156];
      const dword padded = (size + 511) & ~511u;
      if(padded<size)
         return entries.size()!=0;
      if(type=='L' || type=='x'){
         if(size>65536)
            return entries.size()!=0;
         byte *data = (byte*)malloc(size+1);
         if(!data || !st.Read(data, size)){
            free(data);
            return entries.size()!=0;
         }
         data[size] = 0;
         if(type=='L'){
            if(MakeName((const char*)data, long_name))
               have_long = true;
            else
               have_long = false;
         }else{
            const char *p = (const char*)data;
            const char *end = p + size;
            while(p<end){
               dword len = 0;
               const char *q = p;
               while(q<end && *q>='0' && *q<='9')
                  len = len*10 + (*q++-'0');
               if(q>=end || *q!=' ' || len<(dword)(q-p)+2 || p+len>end)
                  break;
               const char *rec = q+1;
               const char *rec_end = p+len-1;             //before the newline
               if(rec_end-rec>5 && !memcmp(rec, "path=", 5)){
                  Cstr_c v;
                  v.Allocate(rec+5, rec_end-rec-5);
                  have_pax = MakeName(v, pax_name);
               }else
               if(rec_end-rec>5 && !memcmp(rec, "size=", 5)){
                  char num[24];
                  int nn = int(rec_end-rec-5);
                  if(nn>23) nn = 23;
                  memcpy(num, rec+5, nn);
                  num[nn] = 0;
                  pax_size = (dword)strtoul(num, NULL, 10);
                  have_pax_size = true;
               }
               p += len;
            }
         }
         free(data);
         if(!st.Skip(padded-size))
            return entries.size()!=0;
         continue;
      }
      if(type=='g'){
         if(!st.Skip(padded))
            return entries.size()!=0;
         continue;
      }
      const dword data_pos = st.Pos();
      bool regular = (type=='0' || type==0 || type=='7');
      Cstr_w name;
      bool name_ok = false;
      if(have_pax){ name = pax_name; name_ok = true; }
      else if(have_long){ name = long_name; name_ok = true; }
      else{
         char full[256+1];
         char prefix[156], nm[101];
         memcpy(nm, h, 100); nm[100] = 0;
         memcpy(prefix, h+345, 155); prefix[155] = 0;
         const bool ustar = !memcmp(h+257, "ustar", 5);
         if(ustar && prefix[0])
            snprintf(full, sizeof(full), "%s/%s", prefix, nm);
         else
            snprintf(full, sizeof(full), "%s", nm);
         name_ok = MakeName(full, name);
         if(regular && nm[0] && nm[strlen(nm)-1]=='/')
            regular = false;                  //old-style directory entry
      }
      if(regular && name_ok){
         S_entry e;
         e.name = name;
         e.size = size;
         e.data_pos = data_pos;
         e.mtime = Octal(h+136, 12, ok);
         entries.push_back(e);
      }
      have_long = have_pax = have_pax_size = false;
      if(!st.Skip(padded))
         return entries.size()!=0;
   }
   return true;
}

//----------------------------

bool C_tar_package::Construct(const wchar *name_hint){

   const dword fsize = src->GetFileSize();
   if(fsize<2)
      return false;
   byte magic[2];
   if(!src->Seek(0) || !src->Read(magic, 2))
      return false;
   gz = (magic[0]==0x1f && magic[1]==0x8b);
   C_ustream st(src, gz);
   if(!st.Reset())
      return false;
   if(!gz)
      return BuildIndex(st) && entries.size();
                              //gzip: a tar inside (first block is a valid header), or a single file
   byte h[512];
   const bool is_tar = st.Read(h, 512) && HeaderValid(h) && (h[0] || !memcmp(h+257, "ustar", 5));
   if(is_tar)
      return BuildIndex(st);
   single_gz = true;
   if(fsize<18)
      return false;
   dword isize = 0;
   if(!src->Seek(fsize-4) || !src->ReadDword(isize))
      return false;
   Cstr_w n;
   dword mtime = 0;
                              //gzip header: ID1 ID2 CM FLG MTIME(4) XFL OS [EXTRA] [NAME] ...
   {
      byte gh[1024];
      dword gl = fsize<sizeof(gh) ? fsize : (dword)sizeof(gh);
      if(src->Seek(0) && src->Read(gh, gl) && gl>=10){
         mtime = gh[4] | (gh[5]<<8) | (gh[6]<<16) | ((dword)gh[7]<<24);
         dword pos = 10;
         const byte flg = gh[3];
         bool ok = true;
         if(flg&4){
            if(pos+2<=gl){
               pos += 2 + (gh[pos] | (gh[pos+1]<<8));
            }else
               ok = false;
         }
         if(ok && (flg&8) && pos<gl){
            char nm[1024];
            dword k = 0;
            while(pos<gl && gh[pos] && k<sizeof(nm)-1)
               nm[k++] = (char)gh[pos++];
            nm[k] = 0;
            if(pos<gl && !gh[pos]){
                              //strip any directory part, then convert
               const char *b0 = nm;
               for(const char *q=nm; *q; q++)
                  if(*q=='/' || *q=='\\')
                     b0 = q+1;
               if(*b0){
                  Cstr_w w;
                  if(MakeName(b0, w) && w.Length())
                     n = w;
               }
            }
         }
      }
   }
   if(!n.Length()){
      const wchar *hint = name_hint ? name_hint : L"";
      const wchar *base = hint;
      for(const wchar *p=hint; *p; p++)
         if(*p=='\\' || *p=='/')
            base = p+1;
      n = base;
      dword nl = n.Length();
      if(nl>3 && n[nl-3]=='.' && ToLower(n[nl-2])=='g' && ToLower(n[nl-1])=='z')
         n = n.Left(nl-3);
      if(!n.Length())
         n = L"file";
   }
   S_entry e;
   e.name = n;
   e.size = isize;
   e.data_pos = 0;
   e.mtime = mtime;
   entries.push_back(e);
   return true;
}

//----------------------------

C_zip_package *CreateTarPackage(const wchar *fname){

   C_file *fp = new(true) C_file;
   if(!fp->Open(fname)){
      delete fp;
      return NULL;
   }
   C_tar_package *tp = new(true) C_tar_package;
   tp->src = fp;
   tp->own_src = true;
   tp->filename = fname;
   if(!tp->Construct(fname)){
      tp->Release();
      return NULL;
   }
   return tp;
}

//----------------------------

C_zip_package *CreateTarPackage(C_file *fp, bool take_ownership, const wchar *name_hint){

   C_tar_package *tp = new(true) C_tar_package;
   tp->src = fp;
   tp->own_src = take_ownership;
   if(!tp->Construct(name_hint)){
      if(!take_ownership)
         tp->src = NULL;
      tp->Release();
      return NULL;
   }
   return tp;
}

//----------------------------
