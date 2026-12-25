// Audio decoders for the test player (AudioDecoders.cpp). Plain C-style interface, no application headers:
// the third-party decoders define macros that must not meet the application's headers.
#ifndef XPLORE_AUDIODECODERS_H
#define XPLORE_AUDIODECODERS_H

struct S_audio_decoder;

// Open a decoder over a file held in memory (the memory must stay valid until AudDecClose).
// Formats: WAV (PCM 8/16/24/32, float) always; MP3, FLAC, Ogg Vorbis when dr_mp3.h, dr_flac.h and
// stb_vorbis.c are present in LibSrc/Linux. NULL = not recognized / not supported.
S_audio_decoder *AudDecOpen(const unsigned char *data, unsigned size);

// Output is always 16-bit signed, interleaved, 1 or 2 channels (more are cut to the first two).
int AudDecChannels(const S_audio_decoder *d);
int AudDecRate(const S_audio_decoder *d);
unsigned AudDecTotalFrames(const S_audio_decoder *d);                 // 0 = unknown
unsigned AudDecRead(S_audio_decoder *d, short *out, unsigned frames); // frames decoded (< frames at the end)
bool AudDecSeek(S_audio_decoder *d, unsigned frame);
void AudDecClose(S_audio_decoder *d);
const char *AudDecFormatName(const S_audio_decoder *d);

#endif
