//----------------------------
// X-plore Linux backend - audio decoders for the test player.
//
// WAV is decoded here. MP3, FLAC and Ogg Vorbis use the single-header libraries below; each one is
// used when its file is in this directory (nothing else to install or link):
//   dr_mp3.h      https://github.com/mackron/dr_libs   (public domain)
//   dr_flac.h     https://github.com/mackron/dr_libs   (public domain)
//   stb_vorbis.c  https://github.com/nothings/stb      (public domain)
// They are C code with C99 habits: if the compiler complains under -std=gnu++98, compile this file
// with -std=gnu++11 (see the note in the Makefile).
//----------------------------

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "AudioDecoders.h"

#if defined(__has_include)
#  if __has_include("dr_mp3.h")
#     define HAVE_DR_MP3 1
#  endif
#  if __has_include("dr_flac.h")
#     define HAVE_DR_FLAC 1
#  endif
#  if __has_include("stb_vorbis.c")
#     define HAVE_STB_VORBIS 1
#  endif
#endif

#ifdef HAVE_DR_MP3
#  define DR_MP3_IMPLEMENTATION
#  include "dr_mp3.h"
#endif
#ifdef HAVE_DR_FLAC
#  define DR_FLAC_IMPLEMENTATION
#  include "dr_flac.h"
#endif
#ifdef HAVE_STB_VORBIS
#  define STB_VORBIS_NO_STDIO
#  include "stb_vorbis.c"
#endif

//----------------------------

enum E_KIND{ K_WAV, K_MP3, K_FLAC, K_VORBIS };

struct S_audio_decoder{
   E_KIND kind;
   int src_channels;            //channels of the file
   int channels;                //channels delivered: 1 or 2
   int rate;
   unsigned total;              //frames, 0 = unknown
   unsigned pos;                //next frame (WAV)

                              //WAV
   const unsigned char *pcm;
   unsigned pcm_size;
   int bits;
   bool is_float;

#ifdef HAVE_DR_MP3
   drmp3 mp3;
#endif
#ifdef HAVE_DR_FLAC
   drflac *flac;
#endif
#ifdef HAVE_STB_VORBIS
   stb_vorbis *vorbis;
#endif
};

//----------------------------

static unsigned Le16(const unsigned char *p){ return p[0] | (p[1]<<8); }
static unsigned Le32(const unsigned char *p){ return p[0] | (p[1]<<8) | (p[2]<<16) | ((unsigned)p[3]<<24); }

static short ClampS16(float f){
   if(f>1.0f) f = 1.0f;
   if(f<-1.0f) f = -1.0f;
   return (short)(f*32767.0f);
}

//----------------------------

static S_audio_decoder *OpenWav(const unsigned char *d, unsigned n){

   if(n<12 || memcmp(d, "RIFF", 4) || memcmp(d+8, "WAVE", 4))
      return NULL;
   unsigned fmt_tag = 0, ch = 0, rate = 0, bits = 0, block = 0;
   const unsigned char *data = NULL;
   unsigned data_size = 0;
   unsigned p = 12;
   while(p+8<=n){
      const unsigned csz = Le32(d+p+4);
      const unsigned char *c = d+p+8;
      const unsigned avail = n-(p+8);
      if(!memcmp(d+p, "fmt ", 4) && csz>=16 && avail>=16){
         fmt_tag = Le16(c);
         ch = Le16(c+2);
         rate = Le32(c+4);
         block = Le16(c+12);
         bits = Le16(c+14);
         if(fmt_tag==0xfffe && csz>=26 && avail>=26)
            fmt_tag = Le16(c+24);               //extensible: the sub-format
      }else
      if(!memcmp(d+p, "data", 4)){
         data = c;
         data_size = csz<avail ? csz : avail;
         break;
      }
      p += 8 + csz + (csz&1);
   }
   if(!data || !ch || !rate || !bits || !block)
      return NULL;
   const bool is_float = (fmt_tag==3);
   if(!(fmt_tag==1 || is_float))
      return NULL;                             //ADPCM and others: not supported
   if(is_float ? bits!=32 : !(bits==8 || bits==16 || bits==24 || bits==32))
      return NULL;
   if(block < ch*(bits/8))
      return NULL;
   S_audio_decoder *a = (S_audio_decoder*)calloc(1, sizeof(S_audio_decoder));
   if(!a)
      return NULL;
   a->kind = K_WAV;
   a->src_channels = (int)ch;
   a->channels = ch>=2 ? 2 : 1;
   a->rate = (int)rate;
   a->pcm = data;
   a->pcm_size = data_size;
   a->bits = (int)bits;
   a->is_float = is_float;
   a->total = data_size / block;
   return a;
}

static unsigned ReadWav(S_audio_decoder *a, short *out, unsigned frames){

   const unsigned block = (unsigned)a->src_channels * (a->bits/8);
   unsigned n = 0;
   while(n<frames && a->pos<a->total){
      const unsigned char *f = a->pcm + (size_t)a->pos*block;
      for(int c=0; c<a->channels; c++){
         const unsigned char *s = f + c*(a->bits/8);
         short v;
         if(a->is_float){
            float fl;
            memcpy(&fl, s, 4);
            v = ClampS16(fl);
         }else
         switch(a->bits){
         case 8: v = (short)((int(s[0])-128)<<8); break;
         case 16: v = (short)Le16(s); break;
         case 24: v = (short)Le16(s+1); break;
         default: v = (short)Le16(s+2); break;
         }
         *out++ = v;
      }
      ++a->pos;
      ++n;
   }
   return n;
}

//----------------------------
// keep the first two channels of interleaved data with 'src' channels

static void CutChannels(short *buf, unsigned frames, int src, int dst){
   if(src==dst)
      return;
   for(unsigned i=0; i<frames; i++)
      for(int c=0; c<dst; c++)
         buf[i*dst+c] = buf[i*src+c];
}

//----------------------------

S_audio_decoder *AudDecOpen(const unsigned char *d, unsigned n){

   if(n<4)
      return NULL;
   if(n>=12 && !memcmp(d, "RIFF", 4))
      return OpenWav(d, n);

#ifdef HAVE_DR_FLAC
   if(!memcmp(d, "fLaC", 4)){
      drflac *f = drflac_open_memory(d, n, NULL);
      if(!f)
         return NULL;
      S_audio_decoder *a = (S_audio_decoder*)calloc(1, sizeof(S_audio_decoder));
      if(!a){ drflac_close(f); return NULL; }
      a->kind = K_FLAC;
      a->flac = f;
      a->src_channels = (int)f->channels;
      a->channels = f->channels>=2 ? 2 : 1;
      a->rate = (int)f->sampleRate;
      a->total = (unsigned)f->totalPCMFrameCount;
      return a;
   }
#endif
#ifdef HAVE_STB_VORBIS
   if(!memcmp(d, "OggS", 4)){
      int err = 0;
      stb_vorbis *v = stb_vorbis_open_memory(d, (int)n, &err, NULL);
      if(!v)
         return NULL;                           //e.g. Opus in Ogg
      stb_vorbis_info info = stb_vorbis_get_info(v);
      S_audio_decoder *a = (S_audio_decoder*)calloc(1, sizeof(S_audio_decoder));
      if(!a){ stb_vorbis_close(v); return NULL; }
      a->kind = K_VORBIS;
      a->vorbis = v;
      a->src_channels = info.channels;
      a->channels = info.channels>=2 ? 2 : 1;
      a->rate = (int)info.sample_rate;
      a->total = stb_vorbis_stream_length_in_samples(v);
      return a;
   }
#endif
#ifdef HAVE_DR_MP3
   {                                              //ID3 tag or an MPEG audio frame sync
      const bool id3 = !memcmp(d, "ID3", 3);
      const bool sync = d[0]==0xff && (d[1]&0xe0)==0xe0;
      if(id3 || sync){
         S_audio_decoder *a = (S_audio_decoder*)calloc(1, sizeof(S_audio_decoder));
         if(!a)
            return NULL;
         if(!drmp3_init_memory(&a->mp3, d, n, NULL)){
            free(a);
            return NULL;
         }
         a->kind = K_MP3;
         a->src_channels = (int)a->mp3.channels;
         a->channels = a->mp3.channels>=2 ? 2 : 1;
         a->rate = (int)a->mp3.sampleRate;
         a->total = (unsigned)drmp3_get_pcm_frame_count(&a->mp3);
         return a;
      }
   }
#endif
   return NULL;
}

//----------------------------

int AudDecChannels(const S_audio_decoder *d){ return d->channels; }
int AudDecRate(const S_audio_decoder *d){ return d->rate; }
unsigned AudDecTotalFrames(const S_audio_decoder *d){ return d->total; }

const char *AudDecFormatName(const S_audio_decoder *d){
   switch(d->kind){
   case K_WAV: return "WAV";
   case K_MP3: return "MP3";
   case K_FLAC: return "FLAC";
   default: return "Ogg Vorbis";
   }
}

//----------------------------

unsigned AudDecRead(S_audio_decoder *a, short *out, unsigned frames){

   if(a->kind==K_WAV)
      return ReadWav(a, out, frames);
                              //the other decoders read all the file's channels; cut them to 2 if needed
   short *tmp = out;
   if(a->src_channels>2){
      tmp = (short*)malloc((size_t)frames*a->src_channels*sizeof(short));
      if(!tmp)
         return 0;
   }
   unsigned n = 0;
   switch(a->kind){
#ifdef HAVE_DR_MP3
   case K_MP3:
      n = (unsigned)drmp3_read_pcm_frames_s16(&a->mp3, frames, tmp);
      break;
#endif
#ifdef HAVE_DR_FLAC
   case K_FLAC:
      n = (unsigned)drflac_read_pcm_frames_s16(a->flac, frames, tmp);
      break;
#endif
#ifdef HAVE_STB_VORBIS
   case K_VORBIS:
      n = (unsigned)stb_vorbis_get_samples_short_interleaved(a->vorbis, a->src_channels, tmp, (int)(frames*a->src_channels));
      break;
#endif
   default:
      break;
   }
   if(tmp!=out){
      CutChannels(tmp, n, a->src_channels, a->channels);
      memcpy(out, tmp, (size_t)n*a->channels*sizeof(short));
      free(tmp);
   }
   return n;
}

//----------------------------

bool AudDecSeek(S_audio_decoder *a, unsigned frame){

   if(a->total && frame>a->total)
      frame = a->total;
   switch(a->kind){
   case K_WAV:
      a->pos = frame;
      return true;
#ifdef HAVE_DR_MP3
   case K_MP3:
      return drmp3_seek_to_pcm_frame(&a->mp3, frame)!=0;
#endif
#ifdef HAVE_DR_FLAC
   case K_FLAC:
      return drflac_seek_to_pcm_frame(a->flac, frame)!=0;
#endif
#ifdef HAVE_STB_VORBIS
   case K_VORBIS:
      return stb_vorbis_seek(a->vorbis, frame)!=0;
#endif
   default:
      return false;
   }
}

//----------------------------

void AudDecClose(S_audio_decoder *a){

   if(!a)
      return;
   switch(a->kind){
#ifdef HAVE_DR_MP3
   case K_MP3: drmp3_uninit(&a->mp3); break;
#endif
#ifdef HAVE_DR_FLAC
   case K_FLAC: drflac_close(a->flac); break;
#endif
#ifdef HAVE_STB_VORBIS
   case K_VORBIS: stb_vorbis_close(a->vorbis); break;
#endif
   default: break;
   }
   free(a);
}
