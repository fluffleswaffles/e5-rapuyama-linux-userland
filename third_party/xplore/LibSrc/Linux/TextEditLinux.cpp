//----------------------------
// X-plore Linux backend - step 2
// Software text editor (single-line and multi-line), built on C_text_editor_common.
//
// Windows/Symbian let a native edit control process the keys. Here the SDL backend offers every
// key-down to LinuxTextEditKey() first; if an editor is active and wants the key, the key
// never reaches the application mode (same effect as the native control grabbing it).
// The mode is told about changes via TextEditNotify (it redraws itself, as on other platforms).
//
// Keys NOT consumed (go to the mode as usual): Enter (unless multi-line), Esc/Back, softkeys,
// Send/Hang, Tab, PageUp/Down, F-keys, Up/Down (the multi-line control moves its own cursor),
// anything with Alt held, Ctrl+<other than A/C/X/V>.
//----------------------------

#include "UserInterface/TextEditorCommon.h"

//----------------------------
// Clipboard: the E5 clipboard shared by all programs (libclip.h: UTF-8 text in /tmp/e5-clip.bin).
// The app's text is UTF-16 (16-bit wchar), converted here.

#include <time.h>
#include "libclip.h"

void C_text_editor::ClipboardCopy(const wchar *text){
   if(!text || !*text)
      return;
   size_t n = 0;
   while(text[n]) ++n;
   char *u = (char*)malloc(n*3 + 1);
   if(!u)
      return;
   size_t o = 0;
   for(size_t i=0; i<n; i++){
      unsigned c = (word)text[i];
      if(c>=0xd800 && c<0xdc00 && i+1<n && (word)text[i+1]>=0xdc00 && (word)text[i+1]<0xe000){
         c = 0x10000 + ((c-0xd800)<<10) + ((word)text[++i]-0xdc00);
      }
      if(c<0x80)
         u[o++] = char(c);
      else if(c<0x800){
         u[o++] = char(0xc0 | (c>>6));
         u[o++] = char(0x80 | (c&0x3f));
      }else if(c<0x10000){
         u[o++] = char(0xe0 | (c>>12));
         u[o++] = char(0x80 | ((c>>6)&0x3f));
         u[o++] = char(0x80 | (c&0x3f));
      }else{
         u[o++] = char(0xf0 | (c>>18));
         u[o++] = char(0x80 | ((c>>12)&0x3f));
         u[o++] = char(0x80 | ((c>>6)&0x3f));
         u[o++] = char(0x80 | (c&0x3f));
      }
   }
   if(o)
      clip_set(u, o);
   free(u);
}

Cstr_w C_text_editor::ClipboardGet(){
   Cstr_w ret;
   char *u = (char*)malloc(CLIP_MAX + 1);
   wchar *w = (wchar*)malloc((CLIP_MAX + 1) * sizeof(wchar));
   if(u && w){
      const int n = clip_get(u, CLIP_MAX + 1);
      size_t o = 0;
      for(int i=0; i<n; ){
         unsigned char b = (unsigned char)u[i];
         unsigned c;
         int extra;
         if(b<0x80){ c = b; extra = 0; }
         else if(b>=0xf0){ c = b&7; extra = 3; }
         else if(b>=0xe0){ c = b&15; extra = 2; }
         else if(b>=0xc0){ c = b&31; extra = 1; }
         else{ ++i; continue; }                   //stray continuation byte
         ++i;
         while(extra-- && i<n && (u[i]&0xc0)==0x80)
            c = (c<<6) | (unsigned char)(u[i++]&0x3f);
         if(c>=0x10000){
            c -= 0x10000;
            w[o++] = wchar(0xd800 + (c>>10));
            w[o++] = wchar(0xdc00 + (c&0x3ff));
         }else
            w[o++] = wchar(c);
      }
      w[o] = 0;
      if(o)
         ret = w;
   }
   free(u);
   free(w);
   return ret;
}

//----------------------------

class C_text_editor_linux: public C_text_editor_common{

   static C_text_editor_linux *active_this;
                              //clipboard bar (Copy/Paste on the softkeys), opened by holding Shift
   static bool bar_visible;
   static bool shift_down, shift_dirty, shift_used;
   static dword shift_t0;

   static dword NowMs(){
      timespec ts;
      clock_gettime(CLOCK_MONOTONIC, &ts);
      return dword(ts.tv_sec*1000 + ts.tv_nsec/1000000);
   }
   static void SetBar(bool on){
      C_text_editor_linux *te = active_this;
      if(bar_visible==on)
         return;
      bar_visible = on;
      if(te)
         te->TextEditNotify(true, false, false);      //redraws the softkey bar
   }

//----------------------------

   bool HasSelection() const{ return cursor_pos!=cursor_sel; }

   void SelRange(int &mn, int &mx) const{
      mn = cursor_pos; mx = cursor_sel;
      if(mn>mx) Swap(mn, mx);
   }

//----------------------------
// A masked password field is cleared by the first edit (like the native controls).

   void DropMask(){
      if(!mask_password)
         return;
      mask_password = false;
      text.clear();
      text.push_back(0);
      cursor_pos = cursor_sel = 0;
      txt_first_char = 0;
   }

//----------------------------

   bool CharAllowed(dword c) const{
      if(c<32 && c!='\n')
         return false;
      if(c=='\n' && !(te_flags&TXTED_ALLOW_EOL))
         return false;
      if((te_flags&TXTED_NUMERIC) && !(c>='0' && c<='9'))
         return false;
      if((te_flags&TXTED_ANSI_ONLY) && c>0xff)
         return false;
      return true;
   }

//----------------------------

   void Insert(const wchar *txt){
      DropMask();
      ReplaceSelection(txt);
   }

//----------------------------
// Start/end of the line the cursor is on (multi-line), or of the whole text (single-line).

   int LineStart(int pos) const{
      if(!(te_flags&TXTED_ALLOW_EOL))
         return 0;
      const wchar *t = text.begin();
      while(pos>0 && t[pos-1]!='\n')
         --pos;
      return pos;
   }
   int LineEnd(int pos) const{
      const int len = int(GetTextLength());
      if(!(te_flags&TXTED_ALLOW_EOL))
         return len;
      const wchar *t = text.begin();
      while(pos<len && t[pos]!='\n')
         ++pos;
      return pos;
   }

//----------------------------

   void CopySelection(){
      int mn, mx;
      SelRange(mn, mx);
      if(mx>mn){
         Cstr_w s;
         s.Allocate(text.begin()+mn, mx-mn);
         ClipboardCopy(s);
      }
   }

//----------------------------

   void DoPaste(){
      if(!CanPaste())
         return;
      Cstr_w c = ClipboardGet();
      Cstr_w f;
      for(dword i=0; i<c.Length(); i++){
         dword ch = c[i];
         if(ch=='\r')
            continue;
         if(ch=='\t')
            ch = ' ';
         if(ch=='\n' && !(te_flags&TXTED_ALLOW_EOL))
            ch = ' ';
         if(CharAllowed(ch))
            f<<wchar(ch);
      }
      if(f.Length())
         Insert(f);
   }

//----------------------------
public:

   C_text_editor_linux(C_application_ui *app, dword flg, int fi, dword ff, dword ml, C_text_editor::C_text_editor_notify *_not):
      C_text_editor_common(app, flg & ~dword(TXTED_REAL_VISIBLE), fi, ff, _not)
   {
      max_len = ml ? ml : 1000;
      if(!(flg&TXTED_CREATE_INACTIVE))
         Activate(true);
      SetCase(CASE_ALL, CASE_CAPITAL);
   }

   ~C_text_editor_linux(){
      Activate(false);
   }

//----------------------------

   virtual void Activate(bool b){
      if(b){
         active_this = this;
         ResetCursor();
      }else
      if(active_this==this){
         active_this = NULL;
         bar_visible = false;
      }
      C_text_editor_common::Activate(b);
   }

//----------------------------

   virtual void Cut(){
      if(IsSecret() || IsReadOnly() || !HasSelection())
         return;
      CopySelection();
      Insert(L"");
      TextEditNotify(false, true, true);
   }
   virtual void Copy(){
      if(!IsSecret())
         CopySelection();
   }
   virtual bool CanPaste() const{
      if(mask_password || IsReadOnly())
         return false;
      return ClipboardGet().Length()!=0;
   }
   virtual void Paste(){
      if(!CanPaste())
         return;
      DoPaste();
      TextEditNotify(false, true, true);
   }

//----------------------------
// Cursor blinking; called from the main loop.

   static void Tick(){
      C_text_editor_linux *te = active_this;
      if(shift_down && !shift_dirty && !shift_used && te && NowMs()-shift_t0 >= 500){
                              //long hold: toggle the bar; the release afterwards is not a tap
         shift_used = true;
         SetBar(!bar_visible);
      }
      if(te && te->TickCursor())
         te->TextEditNotify(true, false, false);
   }

//----------------------------
// Shift tracking: kind 0 = released, 1 = pressed, 2 = another key pressed.

   static void ShiftEvent(int kind){
      switch(kind){
      case 1:
         shift_down = true;
         shift_dirty = shift_used = false;
         shift_t0 = NowMs();
         break;
      case 2:
         if(shift_down)
            shift_dirty = true;           //Shift+key is a normal chord, not a tap/hold
         break;
      case 0:
         if(shift_down && !shift_dirty && !shift_used && bar_visible)
            SetBar(false);                //a plain tap hides the bar
         shift_down = false;
         break;
      }
   }

//----------------------------
// Softkey texts while the bar is shown for this editor.

   static bool BarState(const C_text_editor &te, bool &copy_ok, bool &paste_ok){
      C_text_editor_linux *a = active_this;
      if(!bar_visible || !a || static_cast<const C_text_editor*>(a)!=&te)
         return false;
      copy_ok = !a->IsSecret();
      paste_ok = a->CanPaste();
      return true;
   }

//----------------------------
// Returns true if the key was consumed by the active editor.

   static bool HandleKey(int vk, dword key_bits){

      C_text_editor_linux *te = active_this;
      if(!te)
         return false;
      if(bar_visible){
                              //the right softkey is Esc (K_BACK) on this keypad, F2 gives K_SOFT_SECONDARY
         if(vk==K_SOFT_MENU && !te->IsSecret()){
            te->Copy();
            SetBar(false);
            return true;
         }
         if((vk==K_SOFT_SECONDARY || vk==K_BACK) && te->CanPaste()){
            te->Paste();
            SetBar(false);
            return true;
         }
      }
      if(key_bits&GKEY_ALT)
         return false;
      const bool shift = (key_bits&GKEY_SHIFT);
      const bool ctrl = (key_bits&GKEY_CTRL);
      const bool ro = te->IsReadOnly();
      const bool multi = (te->te_flags&TXTED_ALLOW_EOL);
      const int len = int(te->GetTextLength());

      bool changed = false, moved = false;
      int pos = te->cursor_pos, sel = te->cursor_sel;
      int mn, mx;
      te->SelRange(mn, mx);

      if(ctrl){
         int c = vk;
         if(c>='A' && c<='Z') c += 'a'-'A';
         switch(c){
         case 'a':
            if(te->mask_password) return true;
            te->SetCursorPos(len, 0);
            moved = true;
            break;
         case 'c': te->Copy(); return true;
         case 'x': te->Cut(); return true;
         case 'v': te->Paste(); return true;
         case K_HOME:
         case K_END:
         case K_CURSORLEFT:
         case K_CURSORRIGHT:
            break;                    //handled below
         default:
            return false;
         }
         if(moved){
            te->TextEditNotify(false, true, false);
            return true;
         }
      }

      switch(vk){
      case K_CURSORLEFT:
      case K_CURSORRIGHT:
         if(te->mask_password)
            return true;
         {
            const bool left = (vk==K_CURSORLEFT);
            if(!shift && sel!=pos){
                              //collapse selection to its edge
               pos = left ? mn : mx;
            }else if(ctrl){
                              //word jump
               const wchar *t = te->text.begin();
               if(left){
                  while(pos>0 && t[pos-1]==' ') --pos;
                  while(pos>0 && t[pos-1]!=' ' && t[pos-1]!='\n') --pos;
               }else{
                  while(pos<len && t[pos]!=' ' && t[pos]!='\n') ++pos;
                  while(pos<len && t[pos]==' ') ++pos;
               }
            }else
               pos += left ? -1 : 1;
            pos = Max(0, Min(len, pos));
            if(!shift)
               sel = pos;
            te->SetCursorPos(pos, sel);
            moved = true;
         }
         break;

      case K_HOME:
      case K_END:
         if(te->mask_password)
            return true;
         {
            const bool home = (vk==K_HOME);
            if(ctrl)
               pos = home ? 0 : len;
            else
               pos = home ? te->LineStart(pos) : te->LineEnd(pos);
            if(!shift)
               sel = pos;
            te->SetCursorPos(pos, sel);
            moved = true;
         }
         break;

      case K_CURSORUP:
      case K_CURSORDOWN:
                              //multi-line: the control moves its own cursor
         if(multi)
            return false;
                              //single-line: Up/Down go to start/end of the text; Shift extends the selection
         if(shift){
            te->SetCursorPos(vk==K_CURSORUP ? 0 : len, sel);
            moved = true;
            break;
         }
         if(sel!=pos && !te->mask_password){
                              //drop the selection, but still let the mode see the key (it may move focus)
            const int p = vk==K_CURSORUP ? 0 : len;
            te->SetCursorPos(p, p);
            te->TextEditNotify(false, true, false);
         }
         return false;

      case K_BACKSPACE:
      case K_DEL:
         if(ro)
            return true;
         if(te->mask_password){
            te->DropMask();
            changed = true;
            break;
         }
         if(mx==mn){
            if(vk==K_BACKSPACE){
               if(!mn)
                  return true;
               te->SetCursorPos(mn-1, mn);
            }else{
               if(mn>=len)
                  return true;
               te->SetCursorPos(mn, mn+1);
            }
         }
         te->Insert(L"");
         changed = true;
         break;

      case K_ENTER:
         if(!multi || ro)
            return false;
         te->Insert(L"\n");
         changed = true;
         break;

      default:
         {
            const bool printable = (vk>=32 && vk<K_HARD_1) || vk>K_SEARCH;
            if(!printable)
               return false;
            if(ro || ctrl)
               return ro;         //read-only editors swallow typing; Ctrl+key is not text
            if(!te->CharAllowed(dword(vk)))
               return true;
            wchar s[2] = { wchar(vk), 0 };
            te->Insert(s);
            changed = true;
         }
      }
      te->ResetCursor();
      te->TextEditNotify(false, moved||changed, changed);
      return true;
   }
};

C_text_editor_linux *C_text_editor_linux::active_this;
bool C_text_editor_linux::bar_visible;
bool C_text_editor_linux::shift_down, C_text_editor_linux::shift_dirty, C_text_editor_linux::shift_used;
dword C_text_editor_linux::shift_t0;

//----------------------------
// Hooks used by the SDL backend (SdlGraph.cpp).

bool LinuxTextEditKey(int vk, dword key_bits){ return C_text_editor_linux::HandleKey(vk, key_bits); }
void LinuxTextEditTick(){ C_text_editor_linux::Tick(); }
void LinuxTextEditShiftEvent(int kind){ C_text_editor_linux::ShiftEvent(kind); }

//----------------------------

C_text_editor *C_application_ui::CreateTextEditorInternal(dword flags, int font_index, dword font_flags, const wchar *init_text, dword max_length, C_text_editor::C_text_editor_notify *notify){

   C_text_editor *te = new(true) C_text_editor_linux(this, flags, font_index, font_flags, max_length, notify);
   if(init_text)
      te->SetInitText(init_text);
   return te;
}

//----------------------------
// Input-mode indicator (abc/123) is not drawn on this backend yet.

void C_application_ui::DrawTextEditorState(const C_text_editor &te, dword &soft_button_menu_txt_id, dword &soft_button_secondary_txt_id, int ty){
   bool copy_ok, paste_ok;
   if(C_text_editor_linux::BarState(te, copy_ok, paste_ok)){
      soft_button_menu_txt_id = copy_ok ? SPECIAL_TEXT_COPY : SPECIAL_TEXT_NULL;
      soft_button_secondary_txt_id = paste_ok ? SPECIAL_TEXT_PASTE : SPECIAL_TEXT_NULL;
   }
}

//----------------------------
