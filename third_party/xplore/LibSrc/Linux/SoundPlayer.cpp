//----------------------------
// X-plore Linux backend - sound player (C_simple_sound_player) over SDL audio.
//
// Meant for trying audio files from the file browser, not as a music player: one file at a time,
// the whole file is read into memory, decoding runs in the SDL audio callback.
// Decoders: AudioDecoders.cpp (WAV always; MP3/FLAC/Vorbis when their headers are present).
// Volume 1..10 is a linear gain on top of the system volume.
//----------------------------

#include <SDL.h>
#include <Util.h>
#include <Cstr.h>
#include <C_file.h>
#include <SimpleSoundPlayer.h>
#include <stdlib.h>
#include <string.h>

#include "AudioDecoders.h"

namespace{

const dword MAX_FILE = 64*1024*1024;

class C_sound_player_imp;
C_sound_player_imp *g_active;              //SDL 1.2 has one audio device: only one player plays

class C_sound_player_imp: public C_simple_sound_player{
public:
   S_audio_decoder *dec;
   byte *data;
   int channels, rate;
   unsigned total;                         //frames, 0 = unknown
   volatile unsigned pos;                  //frames given to the device
   volatile bool done;
   volatile int volume;                    //1..10
   bool opened;
   bool paused;

   C_sound_player_imp(): dec(NULL), data(NULL), channels(0), rate(0), total(0), pos(0), done(false), volume(10), opened(false), paused(false){}

   ~C_sound_player_imp(){
      Shutdown();
      AudDecClose(dec);
      free(data);
   }

   void Shutdown(){
      if(opened){
         SDL_CloseAudio();
         opened = false;
      }
      done = true;
      if(g_active==this)
         g_active = NULL;
   }

//----------------------------

   static void SDLCALL Fill(void *ud, Uint8 *stream, int len){
      C_sound_player_imp *p = (C_sound_player_imp*)ud;
      short *out = (short*)stream;
      const unsigned frames = (unsigned)len / (2u * p->channels);
      unsigned n = 0;
      if(!p->done)
         n = AudDecRead(p->dec, out, frames);
      if(n<frames){
         memset(out + n*p->channels, 0, (frames-n)*p->channels*sizeof(short));
         p->done = true;
      }
      p->pos += n;
      const int v = p->volume;
      if(v<10){
         for(unsigned i=0, e=n*p->channels; i<e; i++)
            out[i] = short((int(out[i]) * v) / 10);
      }
   }

//----------------------------

   bool Init(const wchar *fn, int vol){
      C_file fl;
      if(!fl.Open(fn))
         return false;
      const dword sz = fl.GetFileSize();
      if(sz<16 || sz>MAX_FILE)
         return false;
      data = (byte*)malloc(sz);
      if(!data || !fl.Read(data, sz))
         return false;
      dec = AudDecOpen(data, sz);
      if(!dec)
         return false;
      channels = AudDecChannels(dec);
      rate = AudDecRate(dec);
      total = AudDecTotalFrames(dec);
      if(vol>=1)
         volume = vol>10 ? 10 : vol;

      if(g_active)
         g_active->Shutdown();               //the previous one stops
      if(!(SDL_WasInit(SDL_INIT_AUDIO)&SDL_INIT_AUDIO) && SDL_InitSubSystem(SDL_INIT_AUDIO)<0)
         return false;
      SDL_AudioSpec want;
      memset(&want, 0, sizeof(want));
      want.freq = rate;
      want.format = AUDIO_S16SYS;
      want.channels = (Uint8)channels;
      want.samples = 2048;
      want.callback = Fill;
      want.userdata = this;
      if(SDL_OpenAudio(&want, NULL)<0)       //NULL: SDL converts to what the device wants
         return false;
      opened = true;
      g_active = this;
      SDL_PauseAudio(0);
      return true;
   }

//----------------------------

   virtual bool IsDone() const{ return done; }
   virtual dword GetPlayTime() const{
      return total ? dword((unsigned long long)total*1000/rate) : 0;
   }
   virtual dword GetPlayPos() const{
      return dword((unsigned long long)pos*1000/rate);
   }
   virtual void SetPlayPos(dword ms){
      if(!opened)
         return;
      SDL_LockAudio();
      unsigned f = (unsigned)((unsigned long long)ms*rate/1000);
      if(total && f>total)
         f = total;
      if(AudDecSeek(dec, f)){
         pos = f;
         done = false;
      }
      SDL_UnlockAudio();
   }
   virtual void SetVolume(int vol){
      volume = vol<1 ? 1 : vol>10 ? 10 : vol;
   }
   virtual void Pause(){
      if(opened){
         SDL_PauseAudio(1);
         paused = true;
      }
   }
   virtual void Resume(){
      if(opened){
         SDL_PauseAudio(0);
         paused = false;
      }
   }
   virtual bool HasPositioning() const{ return total!=0; }
};

}//anon

//----------------------------

C_simple_sound_player *C_simple_sound_player::Create(const wchar *fn, int volume){

   C_sound_player_imp *p = new(true) C_sound_player_imp;
   if(!p->Init(fn, volume)){
      p->Release();
      return NULL;
   }
   return p;
}

//----------------------------
