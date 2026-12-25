/* e5-recorder - LVGL GUI + background screen recorder for the framebuffer (LVGL version of fbrecgui).
 *
 * Frames are captured into RAM and written to a file only when the capture is over (as in fbrec.c), so the
 * slow SD card cannot disturb the recording. To make long recordings fit, RAM holds only what CHANGED
 * between two frames: the first frame in full, then for every frame "skip N unchanged words, copy M changed
 * words" runs. That same delta stream is what goes into the file (.fbz, usually a few MB); fbz2mp4.py
 * expands/encodes it on the PC. The capture engine below is the one of fbrecgui, unchanged.
 *
 * Start it from GMenU2X:
 *   1. set frame rate, max length, RAM budget and start delay, choose "Start recording"
 *   2. the GUI closes and a background process takes over (GMenU2X comes back on screen)
 *   3. during the delay, start the app you want to record
 *   4. launch e5-recorder again at any time: it shows progress and RAM use and can stop/abort the capture,
 *      and after the capture it shows the result
 *   The capture ends at the max length, when you stop it, or when the RAM budget is full.
 *
 *   e5-recorder [-d OUTDIR] [-f FBDEV]            (-F FONT is accepted and ignored: LVGL has its own fonts)
 *   -d  where the recordings go (default /sd), named rec001.fbz, rec002.fbz, ...
 *   -f  framebuffer device (default /dev/fb0; "demo" = no capture, a fake recorder to try the GUI)
 *       The SDL build (Termux) uses "demo".
 *
 * Output: OUTFILE.fbz = 32-byte header (all little-endian uint32: magic "FBZ1", width, height,
 * frames, real fps x 1000, words per frame, words in the stream, 0) + the delta stream:
 * per frame, records "skip, count, <count words>" until the frame has "words per frame" words;
 * skip = words equal to the previous frame (the first frame is relative to black).
 *   python3 fbz2mp4.py rec001.fbz out.mp4          (needs ffmpeg)
 *
 * Control of the background process: state file /tmp/fbrec.state (first field is its PID),
 * SIGUSR1 = stop and save what was captured, SIGTERM = abort and delete the output.
 * The background process is this same program started again as "e5-recorder --record ..." (exec of
 * /proc/self/exe), so none of the GUI's memory stays allocated while recording.
 *
 * Keys: up/down = select, left/right = change a value, Enter / left softkey = OK, Esc / right softkey = back.
 *
 * More:
 *   - Audio: with "Audio" on, what the programs play is recorded from e5-audiod's tap and written as
 *     recNNN.wav next to the .fbz (same time axis: mux them on the PC, see the README).
 *   - Capture key (Settings): ONE key combination, in any app. Idle: it takes a screenshot or starts
 *     a video (Capture: Screenshot / Video). During a video: it stops it (SIGUSR2: the frames stay in
 *     RAM, state "stopped") and brings the GUI up to Save (SIGUSR1) or Discard (SIGTERM). It is handled
 *     by "e5-recorder --hotkeys", a small background process that only LISTENS to /dev/input (the keys
 *     still reach the app). Started by the GUI when a key is set, stopped from Settings > Key listener.
 *     Beeps (through aplay, no file) tell start and stop.
 *   - Settings are kept in $HOME/e5-recorder.conf.
 *
 *   e5-recorder --record FPS SECS DELAY RAM_MB OUTFILE FBDEV [AUDIO]   (background recorder)
 *   e5-recorder --hotkeys [-d OUTDIR] [-f FBDEV]                        (key listener)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <errno.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <poll.h>
#include <dirent.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <stdarg.h>
#include "lvapp.h"

#define STATE_FILE "/tmp/fbrec.state"
#define HK_PID "/tmp/e5-hotkeys.pid"
#define HK_LOG "/tmp/e5-hotkeys.log"
#define GUI_PID "/tmp/e5-recorder-gui.pid"
#define HK_MAX 3

/* How the screen is read: 1 = mmap() of the frame buffer (default), 0 = pread() on /dev/fb0
 * (like dd). Build with -DREC_FB_MMAP=0 to use pread(). */
#ifndef REC_FB_MMAP
#define REC_FB_MMAP 1
#endif

/* ------------------------------------------------------------------------------------ */
/* ------------------------------------------------------------------------------------ */
/* capture engine (background process)                                                  */
/* ------------------------------------------------------------------------------------ */

struct rec {
	int fps, secs, delay, ram_mb, audio;
	char out[256];
	char fbdev[64];
};

static volatile sig_atomic_t g_stop, g_abort, g_hold;   /* hold: stopped by the hotkey, wait for save / discard */
static int g_sfd = -1;
static int g_used_kb, g_budget_kb; /* compressed stream in RAM, reported in the state file */
static int g_audio_state;          /* 0 = off, 1 = recording sound, 2 = wanted but e5-audiod is not there */

static void on_usr1(int s) { (void)s; g_stop = 1; }
static void on_term(int s) { (void)s; g_abort = 1; g_stop = 1; }
static void on_usr2(int s) { (void)s; g_hold = 1; g_stop = 1; }

static long long now_ns(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void sleep_until(long long t)
{
	struct timespec ts;
	ts.tv_sec = t / 1000000000LL;
	ts.tv_nsec = t % 1000000000LL;
	clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL);
}

/* free RAM in bytes (MemAvailable, else MemFree + Cached/2) */
static long long free_ram(void)
{
	FILE *f = fopen("/proc/meminfo", "r");
	char line[128];
	long long avail = -1, fr = 0, cached = 0, kb;
	if (!f) return 16LL << 20;
	while (fgets(line, sizeof line, f)) {
		if (sscanf(line, "MemAvailable: %lld kB", &kb) == 1) avail = kb;
		else if (sscanf(line, "MemFree: %lld kB", &kb) == 1) fr = kb;
		else if (sscanf(line, "Cached: %lld kB", &kb) == 1) cached = kb;
	}
	fclose(f);
	if (avail < 0) avail = fr + cached / 2;
	return avail * 1024;
}

/* STATE: waiting recording stopped (kept in RAM, waits for save/discard) writing done error
 * state line: "PID STATE DONE TOTAL FPS LATE USED_KB BUDGET_KB AUDIO FILE"
 * (the file field holds an error word when STATE is "error") */
static void put_state(const char *st, int done, int total, double fps, int late, const char *file)
{
	char b[400];
	int n;
	if (g_sfd < 0) return;
	n = snprintf(b, sizeof b, "%d %s %d %d %.2f %d %d %d %d %s\n", (int)getpid(), st, done, total, fps,
		     late, g_used_kb, g_budget_kb, g_audio_state, file);
	if (pwrite(g_sfd, b, n, 0) == n) {
		if (ftruncate(g_sfd, n)) { /* ignore */ }
	}
}

#define FAIL(msg) do { put_state("error", 0, 0, 0, 0, msg); return 1; } while (0)

/* Frame = records "skip, count, count literal words" until the frame has nw words.
 * Words that equal the previous frame are skipped; runs of 3+ equal words end a literal run
 * (a shorter gap is cheaper to copy than to break). Worst case output: nw + 2 words. */
static size_t encode_frame(uint32_t *o, const uint32_t *cur, const uint32_t *prev, size_t nw)
{
	size_t pos = 0, n = 0;
	while (pos < nw) {
		size_t skip = 0, end, k, eq = 0;
		while (pos + skip < nw && cur[pos + skip] == prev[pos + skip]) skip++;
		pos += skip;
		if (pos >= nw) {
			o[n++] = (uint32_t)skip;
			o[n++] = 0;
			break;
		}
		end = pos;
		for (k = pos; k < nw; k++) {
			if (cur[k] != prev[k]) {
				end = k + 1;
				eq = 0;
			} else if (++eq >= 3) {
				break;
			}
		}
		o[n++] = (uint32_t)skip;
		o[n++] = (uint32_t)(end - pos);
		memcpy(o + n, cur + pos, (end - pos) * 4);
		n += end - pos;
		pos = end;
	}
	return n;
}

/* decoding is done on the PC (fbz2mp4.py): apply the records of a frame on top of the
 * previous frame */

static int write_all(int fd, const uint8_t *p, size_t n)
{
	while (n) {
		ssize_t k = write(fd, p, n);
		if (k < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		p += k;
		n -= (size_t)k;
	}
	return 0;
}

/* ---- BEGIN CORE (no LVGL: also tested on a PC) ---------------------------------------- */

/* PNG, written without a library: the image data goes in "stored" (uncompressed) deflate blocks,
 * so a 320x240 screenshot is about 230 KB but any viewer opens it. */
static uint32_t crc_tab[256];

static void crc_init(void)
{
	uint32_t n, k, c;
	if (crc_tab[1]) return;
	for (n = 0; n < 256; n++) {
		c = n;
		for (k = 0; k < 8; k++) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
		crc_tab[n] = c;
	}
}

static uint32_t crc_upd(uint32_t crc, const uint8_t *p, size_t n)
{
	crc = ~crc;
	while (n--) crc = crc_tab[(crc ^ *p++) & 0xff] ^ (crc >> 8);
	return ~crc;
}

static void be32(uint8_t *p, uint32_t v) { p[0] = v >> 24; p[1] = v >> 16; p[2] = v >> 8; p[3] = v; }

static int png_chunk(int fd, const char *type, const uint8_t *data, size_t n)
{
	uint8_t h[8], t[4];
	uint32_t crc;
	be32(h, (uint32_t)n);
	memcpy(h + 4, type, 4);
	memcpy(t, type, 4);
	crc = crc_upd(0, t, 4);
	if (n) crc = crc_upd(crc, data, n);
	be32(t, crc);
	if (write(fd, h, 8) != 8) return -1;
	if (n && write(fd, data, n) != (ssize_t)n) return -1;
	return write(fd, t, 4) == 4 ? 0 : -1;
}

/* raw = h rows of (1 filter byte = 0, then w RGB triples) */
static int png_write_raw(const char *path, int w, int h, const uint8_t *raw)
{
	static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', 13, 10, 26, 10 };
	size_t rawlen = (size_t)h * (1 + 3 * (size_t)w), nblk = (rawlen + 65534) / 65535;
	size_t zlen = 2 + nblk * 5 + rawlen + 4, pos = 2, off = 0, i;
	uint8_t *z = malloc(zlen), ihdr[13];
	uint32_t a = 1, b = 0;
	int fd, rc = -1;
	if (!z) return -1;
	crc_init();
	z[0] = 0x78;
	z[1] = 0x01;
	while (off < rawlen) {
		size_t n = rawlen - off > 65535 ? 65535 : rawlen - off;
		z[pos++] = off + n == rawlen;
		z[pos++] = n & 255;
		z[pos++] = n >> 8;
		z[pos++] = ~n & 255;
		z[pos++] = (~n >> 8) & 255;
		memcpy(z + pos, raw + off, n);
		pos += n;
		off += n;
	}
	for (i = 0; i < rawlen; i++) {
		a = (a + raw[i]) % 65521;
		b = (b + a) % 65521;
	}
	be32(z + pos, (b << 16) | a);
	be32(ihdr, (uint32_t)w);
	be32(ihdr + 4, (uint32_t)h);
	ihdr[8] = 8;	/* bit depth */
	ihdr[9] = 2;	/* RGB */
	ihdr[10] = ihdr[11] = ihdr[12] = 0;
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		if (write(fd, sig, 8) == 8 && !png_chunk(fd, "IHDR", ihdr, 13) && !png_chunk(fd, "IDAT", z, zlen) &&
		    !png_chunk(fd, "IEND", NULL, 0))
			rc = 0;
		if (rc == 0) fsync(fd);
		close(fd);
		if (rc) unlink(path);
	}
	free(z);
	return rc;
}

/* ---- audio: a copy of what the programs play, from e5-audiod's tap (see e5-tapdump.c there).
 * The tap sends S16_LE frames with a CLOCK_MONOTONIC time stamp, the same clock as the video
 * frames, so a block is placed on the video's time axis and gaps stay silent. Keep these
 * definitions in step with audiotap.h of e5-audiod. */
#define TAP_PATH "/run/e5-rt/audio-tap"
#define TAP_MAGIC 0x31543545u	/* "E5T1" */
enum { TAP_FORMAT = 1, TAP_AUDIO = 2, TAP_START = 3, TAP_END = 4 };
struct tap_hdr {
	uint32_t magic;
	uint16_t type;
	uint16_t channels;
	uint32_t rate;
	uint32_t bytes;
	uint64_t ts_ns;
} __attribute__((packed));

enum { AUD_OFF, AUD_FULL, AUD_LIGHT };	/* light = mono, half the sample rate: a quarter of the RAM */
#define AUD_RATE 48000			/* what e5-audiod sends; the buffer is sized for it */

struct aud {
	int mode, fd;
	uint32_t in_rate, out_rate;
	unsigned in_ch, out_ch;
	int16_t *buf;			/* out_ch interleaved frames */
	size_t cap, written;		/* in frames */
	long long t0;
	int phase;			/* light: 1 = one input sample waits for its pair */
	int32_t carry;
};

static size_t aud_bytes(int mode, int secs)
{
	if (mode == AUD_OFF) return 0;
	return ((size_t)secs + 2) * AUD_RATE * (mode == AUD_FULL ? 4 : 2) / (mode == AUD_FULL ? 1 : 2);
}

/* the memory first (so no page faults while recording); the socket is opened at the start */
static int aud_alloc(struct aud *a, int mode, int secs)
{
	size_t bytes = aud_bytes(mode, secs), i;
	memset(a, 0, sizeof *a);
	a->fd = -1;
	a->mode = mode;
	if (mode == AUD_OFF) return 0;
	a->out_ch = mode == AUD_FULL ? 2 : 1;
	a->in_rate = AUD_RATE;
	a->in_ch = 2;
	a->out_rate = mode == AUD_FULL ? AUD_RATE : AUD_RATE / 2;
	a->cap = bytes / (a->out_ch * 2);
	a->buf = malloc(bytes);
	if (!a->buf) return -1;
	for (i = 0; i < bytes; i += 4096) ((volatile char *)a->buf)[i] = 0;
	memset(a->buf, 0, bytes);
	return 0;
}

/* 0 = connected, -1 = no e5-audiod: record without sound */
static int aud_connect(struct aud *a, const char *path, long long t0)
{
	struct sockaddr_un sa;
	int rcv = 256 * 1024;
	a->t0 = t0;
	if (a->mode == AUD_OFF) return -1;
	a->fd = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (a->fd < 0) return -1;
	memset(&sa, 0, sizeof sa);
	sa.sun_family = AF_UNIX;
	snprintf(sa.sun_path, sizeof sa.sun_path, "%s", path);
	if (connect(a->fd, (struct sockaddr *)&sa, sizeof sa)) {
		close(a->fd);
		a->fd = -1;
		return -1;
	}
	setsockopt(a->fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);
	return 0;
}

static void aud_block(struct aud *a, const struct tap_hdr *h, const int16_t *s)
{
	size_t nin = h->bytes / (2 * a->in_ch), i, want;
	unsigned long long el = h->ts_ns > (unsigned long long)a->t0 ? h->ts_ns - (unsigned long long)a->t0 : 0, w;
	/* a block is stamped when it was read, i.e. it ENDS about then: place its start */
	w = el * a->in_rate / 1000000000ull;
	w = w > nin ? w - nin : 0;
	want = (size_t)(a->mode == AUD_FULL ? w : w / 2);
	if (want > a->written + a->out_rate / 100) {		/* a real gap (> 10 ms): leave it silent */
		a->written = want < a->cap ? want : a->cap;
		a->phase = 0;
	}
	for (i = 0; i < nin && a->written < a->cap; i++) {
		int l = s[i * a->in_ch], r = a->in_ch > 1 ? s[i * a->in_ch + 1] : l;
		if (a->mode == AUD_FULL) {
			a->buf[a->written * 2] = (int16_t)l;
			a->buf[a->written * 2 + 1] = (int16_t)r;
			a->written++;
		} else {
			int m = (l + r) / 2;
			if (!a->phase) {
				a->carry = m;
				a->phase = 1;
			} else {
				a->buf[a->written++] = (int16_t)((a->carry + m) / 2);
				a->phase = 0;
			}
		}
	}
}

/* read everything the tap has queued (never blocks) */
static void aud_pump(struct aud *a)
{
	static uint8_t buf[sizeof(struct tap_hdr) + 65536] __attribute__((aligned(4)));
	ssize_t n;
	if (a->fd < 0) return;
	while ((n = recv(a->fd, buf, sizeof buf, MSG_DONTWAIT)) > 0) {
		struct tap_hdr h;
		if (n < (ssize_t)sizeof h) continue;
		memcpy(&h, buf, sizeof h);
		if (h.magic != TAP_MAGIC) continue;
		if (h.type == TAP_FORMAT) {
			if (h.rate) {
				a->in_rate = h.rate;
				if (a->mode == AUD_FULL) a->out_rate = h.rate;
				else a->out_rate = h.rate / 2;
			}
			if (h.channels == 1 || h.channels == 2) a->in_ch = h.channels;
		} else if (h.type == TAP_AUDIO && h.bytes && n == (ssize_t)(sizeof h + h.bytes)) {
			aud_block(a, &h, (const int16_t *)(const void *)(buf + sizeof h));
		}
	}
	if (n == 0) {		/* e5-audiod went away: keep what we have */
		close(a->fd);
		a->fd = -1;
	}
}

static void le32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static void le16(uint8_t *p, unsigned v) { p[0] = v; p[1] = v >> 8; }

/* write the WAV; `nframes` = length of the recording on the same time axis (the tail is silence) */
static int aud_write_wav(struct aud *a, const char *path, size_t nframes)
{
	uint8_t h[44];
	size_t bytes, done = 0;
	int fd;
	if (nframes < a->written) nframes = a->written;
	if (nframes > a->cap) nframes = a->cap;
	bytes = nframes * a->out_ch * 2;
	memset(h, 0, sizeof h);
	memcpy(h, "RIFF", 4);
	le32(h + 4, (uint32_t)(36 + bytes));
	memcpy(h + 8, "WAVEfmt ", 8);
	le32(h + 16, 16);
	le16(h + 20, 1);
	le16(h + 22, a->out_ch);
	le32(h + 24, a->out_rate);
	le32(h + 28, a->out_rate * a->out_ch * 2);
	le16(h + 32, a->out_ch * 2);
	le16(h + 34, 16);
	memcpy(h + 36, "data", 4);
	le32(h + 40, (uint32_t)bytes);
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd < 0) return -1;
	if (write(fd, h, 44) != 44) { close(fd); return -1; }
	while (done < bytes) {
		size_t c = bytes - done > (1 << 20) ? (1 << 20) : bytes - done;
		ssize_t r = write(fd, (const uint8_t *)a->buf + done, c);
		if (r <= 0) { close(fd); return -1; }
		done += (size_t)r;
	}
	fsync(fd);
	close(fd);
	return 0;
}

/* ---- END CORE ---------------------------------------------------------------------------- */

/* wait for `target` while draining the audio tap; returns early when asked to stop */
static void wait_until(long long target, struct aud *a)
{
	for (;;) {
		long long t = now_ns();
		long long ms;
		struct pollfd p;
		if (a->fd >= 0) aud_pump(a);
		if (g_stop || t >= target) return;
		if (a->fd < 0) {
			sleep_until(target);
			return;
		}
		p.fd = a->fd;
		p.events = POLLIN;
		p.revents = 0;
		ms = (target - t + 999999) / 1000000;
		if (ms > 20) ms = 20;
		poll(&p, 1, (int)ms);
	}
}

static void wav_path(const char *fbz, char *out, size_t n)
{
	const char *dot = strrchr(fbz, '.'), *sl = strrchr(fbz, '/');
	size_t len = dot && (!sl || dot > sl) ? (size_t)(dot - fbz) : strlen(fbz);
	snprintf(out, n, "%.*s.wav", (int)len, fbz);
}

/* stopped with the hotkey: keep the frames and wait for "save" (USR1) or "discard" (TERM);
 * after 15 minutes without an answer it saves */
static void hold_for_decision(int got, int planned, int late, const char *file)
{
	int i;
	g_hold = 0;
	g_stop = 0;
	g_abort = 0;
	put_state("stopped", got, planned, 0, late, file);
	for (i = 0; i < 9000 && !g_stop; i++) usleep(100000);
}

static int run_capture(struct rec *r)
{
	struct fb_var_screeninfo vi;
	struct fb_fix_screeninfo fi;
	int fd, out, w, h, bpp, i, y, x, planned, got, n;
	size_t fsize, nw, capw, sw = 0;
	uint8_t *map, *base, *row;
	uint32_t *stream, *cur, *prev;
	long long *ts, period, start, behind = 0, total, avail, streambytes, tsbytes;
	int rs, gs, bs;
	double real;
	struct aud aud;
	long long t_end;

	g_sfd = open(STATE_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	put_state("waiting", r->delay, r->delay, 0, 0, r->out);

	fd = open(r->fbdev, O_RDONLY);
	if (fd < 0 || ioctl(fd, FBIOGET_VSCREENINFO, &vi) || ioctl(fd, FBIOGET_FSCREENINFO, &fi))
		FAIL("cannot_open_fb");
	w = vi.xres;
	h = vi.yres;
	bpp = vi.bits_per_pixel;
	if (bpp != 16 && bpp != 32) FAIL("unsupported_bpp");
#if REC_FB_MMAP
	map = mmap(NULL, fi.smem_len, PROT_READ, MAP_SHARED, fd, 0);
	if (map == MAP_FAILED) FAIL("mmap_failed");
	base = map + (size_t)vi.yoffset * fi.line_length;
#else
	(void)map;
	base = NULL;
#endif
	rs = vi.red.offset;
	gs = vi.green.offset;
	bs = vi.blue.offset;

	fsize = (size_t)w * h * 2;
	if (fsize & 3) FAIL("odd_size");
	nw = fsize / 4;
	planned = r->fps * r->secs;
	tsbytes = (long long)sizeof(long long) * planned;

	/* the budget covers everything: stream, two frames, timestamps */
	total = (long long)r->ram_mb << 20;
	avail = free_ram() * 3 / 4;
	if (total > avail) total = avail;
	streambytes = total - 2 * (long long)fsize - tsbytes - (long long)fi.line_length - (long long)aud_bytes(r->audio, r->secs);
	if (streambytes < 2 * ((long long)fsize + 8)) FAIL("no_ram");
	capw = (size_t)streambytes / 4;

	stream = malloc(capw * 4);
	cur = calloc(1, fsize);
	prev = calloc(1, fsize); /* the first frame is encoded against black */
	ts = malloc((size_t)tsbytes);
	row = malloc(fi.line_length);
	if (!stream || !cur || !prev || !ts || !row) FAIL("out_of_memory");
	memset(stream, 0, capw * 4); /* really get the pages now, not during the capture */
	if (aud_alloc(&aud, r->audio, r->secs)) FAIL("out_of_memory");
	g_audio_state = r->audio ? 1 : 0;
	g_budget_kb = (int)(capw / 256);
	g_used_kb = 0;

	out = open(r->out, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (out < 0) FAIL("cannot_create_file");

	/* start delay: time to leave this GUI and start the app */
	for (n = r->delay * 10; n > 0 && !g_stop; n--) {
		if (n % 10 == 0) put_state("waiting", n / 10, r->delay, 0, 0, r->out);
		usleep(100000);
	}
	if (g_stop) {
		close(out);
		unlink(r->out);
		FAIL("cancelled");
	}

	period = 1000000000LL / r->fps;
	start = now_ns();
	if (r->audio && aud_connect(&aud, TAP_PATH, start)) g_audio_state = 2;    /* no e5-audiod: video only */
	for (i = 0; i < planned && !g_stop; i++) {
		uint16_t *dst = (uint16_t *)cur;
		uint32_t *tmp;
		long long target, t;
		if (capw - sw < nw + 2) break; /* RAM budget full */
		target = start + (long long)i * period;
		t = now_ns();
		if (t < target) wait_until(target, &aud);
		else if (t > target + period) behind++;
		if (g_stop) break;
		ts[i] = now_ns();
		for (y = 0; y < h; y++) {
#if REC_FB_MMAP
			memcpy(row, base + (size_t)y * fi.line_length, (size_t)w * (bpp / 8));
#else
			if (pread(fd, row, (size_t)w * (bpp / 8),
				  (off_t)((size_t)(vi.yoffset + y) * fi.line_length)) != (ssize_t)((size_t)w * (bpp / 8)))
				memset(row, 0, (size_t)w * (bpp / 8));
#endif
			if (bpp == 16) {
				memcpy(dst, row, (size_t)w * 2); /* assumes the fb itself is RGB565 */
			} else {
				const uint32_t *p = (const uint32_t *)row;
				for (x = 0; x < w; x++) {
					uint32_t px = p[x];
					dst[x] = (uint16_t)((((px >> (rs + 3)) & 0x1f) << 11) |
							    (((px >> (gs + 2)) & 0x3f) << 5) |
							    ((px >> (bs + 3)) & 0x1f));
				}
			}
			dst += w;
		}
		if (aud.fd >= 0) aud_pump(&aud);
		sw += encode_frame(stream + sw, cur, prev, nw);
		tmp = cur; /* this frame is the reference for the next one */
		cur = prev;
		prev = tmp;
		g_used_kb = (int)(sw / 256);
		if (i % r->fps == 0) put_state("recording", i, planned, 0, (int)behind, r->out);
	}
	got = i;
	t_end = now_ns();
	if (aud.fd >= 0) {                          /* the sound ends with the picture */
		aud_pump(&aud);
		close(aud.fd);
		aud.fd = -1;
	}
	if (g_hold && !g_abort && got >= 2) hold_for_decision(got, planned, (int)behind, r->out);
	if (g_abort) {
		close(out);
		unlink(r->out);
		FAIL("aborted");
	}
	if (got < 2) {
		close(out);
		unlink(r->out);
		FAIL("too_short");
	}

	real = (got - 1) * 1e9 / (double)(ts[got - 1] - ts[0]);
	signal(SIGUSR1, SIG_IGN);
	signal(SIGTERM, SIG_IGN); /* too late to stop, the card is being written */
	put_state("writing", 0, 100, real, (int)behind, r->out);
	{
		uint32_t hdr[8];
		const uint8_t *p = (const uint8_t *)stream;
		size_t total_b = sw * 4, left = total_b;
		memcpy(hdr, "FBZ1", 4);
		hdr[1] = (uint32_t)w;
		hdr[2] = (uint32_t)h;
		hdr[3] = (uint32_t)got;
		hdr[4] = (uint32_t)(real * 1000.0 + 0.5);
		hdr[5] = (uint32_t)nw;
		hdr[6] = (uint32_t)sw;
		hdr[7] = 0;
		if (write_all(out, (const uint8_t *)hdr, sizeof hdr) < 0) FAIL("write_failed");
		while (left) {
			size_t c = left > (1 << 20) ? (1 << 20) : left;
			if (write_all(out, p, c) < 0) FAIL("write_failed");
			p += c;
			left -= c;
			put_state("writing", (int)(100 - (long long)left * 100 / (long long)total_b), 100, real,
				  (int)behind, r->out);
		}
	}
	fsync(out);
	close(out);
	if (r->audio && g_audio_state == 1) {       /* the sound, next to the video, same length */
		char wav[300];
		wav_path(r->out, wav, sizeof wav);
		put_state("writing", 100, 100, real, (int)behind, r->out);
		if (aud_write_wav(&aud, wav, (size_t)((t_end - start) / 1000 * aud.out_rate / 1000000)) < 0) {
			unlink(wav);
			g_audio_state = 2;
		}
	}
	put_state("done", got, planned, real, (int)behind, r->out);
	return 0;
}


/* A fake recorder (framebuffer "demo"): same state file, no capture. Lets the GUI be tried on a PC. */
static int run_demo(struct rec *r)
{
	int i, n, planned = r->fps * r->secs, steps = 40, late = 0;
	g_sfd = open(STATE_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	g_budget_kb = r->ram_mb * 1024;
	g_audio_state = r->audio ? 1 : 0;
	put_state("waiting", r->delay, r->delay, 0, 0, r->out);
	for (n = r->delay * 10; n > 0 && !g_stop; n--) {
		if (n % 10 == 0) put_state("waiting", n / 10, r->delay, 0, 0, r->out);
		usleep(100000);
	}
	if (g_stop) FAIL("cancelled");
	for (i = 0; i < steps && !g_stop; i++) {
		g_used_kb = g_budget_kb * 7 / 10 * i / steps;
		if (i == 20) late = 3;
		put_state("recording", planned * i / steps, planned, 0, late, r->out);
		usleep(300000);
	}
	if (g_hold && !g_abort) hold_for_decision(planned * i / steps, planned, late, r->out);
	if (g_abort) FAIL("aborted");
	for (i = 0; i <= 100; i += 10) {
		put_state("writing", i, 100, r->fps, late, r->out);
		usleep(150000);
	}
	put_state("done", planned, planned, r->fps - 0.12, late, r->out);
	return 0;
}

/* the background process: its own session, no terminal, no GUI */
static int record_main(struct rec *r)
{
	setsid();
	signal(SIGHUP, SIG_IGN);
	signal(SIGUSR1, on_usr1);
	signal(SIGTERM, on_term);
	signal(SIGUSR2, on_usr2);
	if (chdir("/")) { /* ignore */ }
	{
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) {
			dup2(nul, 0);
			dup2(nul, 1);
			dup2(nul, 2);
			if (nul > 2) close(nul);
		}
	}
	return !strcmp(r->fbdev, "demo") ? run_demo(r) : run_capture(r);
}

/* ------------------------------------------------------------------------------------ */
/* helpers of the GUI                                                                    */
/* ------------------------------------------------------------------------------------ */
static void fb_size(const char *dev, int *w, int *h)
{
	struct fb_var_screeninfo vi;
	int fd = open(dev, O_RDONLY);
	*w = 320;
	*h = 240;
	if (fd < 0) return;
	if (!ioctl(fd, FBIOGET_VSCREENINFO, &vi) && vi.xres && vi.yres) {
		*w = vi.xres;
		*h = vi.yres;
	}
	close(fd);
}

static void next_file(const char *dir, const char *prefix, const char *ext, char *out, size_t n)
{
	struct stat st;
	int i;
	for (i = 1; i < 10000; i++) {
		snprintf(out, n, "%s/%s%03d%s", dir, prefix, i, ext);
		if (stat(out, &st) < 0) return;
	}
}

static const char *base_name(const char *p)
{
	const char *s = strrchr(p, '/');
	return s ? s + 1 : p;
}

/* state of a running or finished background capture */
struct st {
	int pid, done, total, late, used, budget, audio;
	float fps;
	char state[16];
	char file[256];
};

static int read_state(struct st *s)
{
	FILE *f = fopen(STATE_FILE, "r");
	int n;
	if (!f) return 0;
	n = fscanf(f, "%d %15s %d %d %f %d %d %d %d %255s", &s->pid, s->state, &s->done, &s->total, &s->fps,
		   &s->late, &s->used, &s->budget, &s->audio, s->file);
	fclose(f);
	return n == 10;
}

static int is_running(const struct st *s)
{
	return !strcmp(s->state, "waiting") || !strcmp(s->state, "recording") || !strcmp(s->state, "stopped") ||
	       !strcmp(s->state, "writing");
}

/* ------------------------------------------------------------------------------------ */
/* settings file, screenshot, hotkeys                                                    */
/* ------------------------------------------------------------------------------------ */
static const int fpslist[] = { 5, 8, 10, 12, 15, 20, 24, 25, 30 };
#define NFPS ((int)(sizeof fpslist / sizeof fpslist[0]))
static int v_fi = 4, v_secs = 60, v_delay = 5, v_ram = -1, v_audio = AUD_OFF;
static char outdir[256] = "/sd";
enum { MODE_SHOT, MODE_VIDEO };
static int v_mode = MODE_VIDEO, v_beep = 1, v_listen = 1;   /* v_listen: the key listener may run */
static int hk_cap[HK_MAX], n_cap;           /* the one key combination */

static const char *conf_path(void)
{
	static char p[300];
	const char *h = getenv("HOME");
	snprintf(p, sizeof p, "%s/e5-recorder.conf", h && h[0] ? h : "/tmp");
	return p;
}

static int hk_parse(const char *s, int *out)
{
	int n = 0;
	while (*s && n < HK_MAX) {
		int c = atoi(s);
		if (c > 0 && c < KEY_MAX) out[n++] = c;
		while (*s && *s != '+') s++;
		if (*s == '+') s++;
	}
	return n;
}

static void hk_format(const int *c, int n, char *out, size_t sz)
{
	int i;
	size_t o = 0;
	out[0] = 0;
	for (i = 0; i < n && o + 8 < sz; i++)
		o += (size_t)snprintf(out + o, sz - o, i ? "+%d" : "%d", c[i]);
}

static void conf_load(void)
{
	FILE *f = fopen(conf_path(), "r");
	char line[300];
	if (!f) return;
	while (fgets(line, sizeof line, f)) {
		char *v = strchr(line, '='), *nl;
		if (!v) continue;
		*v++ = 0;
		if ((nl = strchr(v, '\n'))) *nl = 0;
		if (!strcmp(line, "dir") && v[0] == '/') snprintf(outdir, sizeof outdir, "%s", v);
		else if (!strcmp(line, "fps")) {
			int i, fps = atoi(v);
			for (i = 0; i < NFPS; i++) if (fpslist[i] == fps) v_fi = i;
		} else if (!strcmp(line, "secs")) v_secs = atoi(v) < 1 ? 1 : atoi(v) > 600 ? 600 : atoi(v);
		else if (!strcmp(line, "delay")) v_delay = atoi(v) < 0 ? 0 : atoi(v) > 30 ? 30 : atoi(v);
		else if (!strcmp(line, "ram")) v_ram = atoi(v) < 8 ? -1 : atoi(v);
		else if (!strcmp(line, "audio")) v_audio = atoi(v) < 0 || atoi(v) > AUD_LIGHT ? AUD_OFF : atoi(v);
		else if (!strcmp(line, "key")) n_cap = hk_parse(v, hk_cap);
		else if (!strcmp(line, "mode")) v_mode = atoi(v) == MODE_SHOT ? MODE_SHOT : MODE_VIDEO;
		else if (!strcmp(line, "beep")) v_beep = atoi(v) != 0;
		else if (!strcmp(line, "listen")) v_listen = atoi(v) != 0;
	}
	fclose(f);
}

static void conf_save(void)
{
	FILE *f = fopen(conf_path(), "w");
	char a[32];
	if (!f) return;
	hk_format(hk_cap, n_cap, a, sizeof a);
	fprintf(f, "mode=%d\ndir=%s\nfps=%d\nsecs=%d\ndelay=%d\nram=%d\naudio=%d\nbeep=%d\nlisten=%d\nkey=%s\n", v_mode, outdir,
		fpslist[v_fi], v_secs, v_delay, v_ram, v_audio, v_beep, v_listen, a);
	fclose(f);
}

/* ---- screenshot: the frame buffer as a PNG */
static int take_shot(const char *fbdev, const char *out)
{
	struct fb_var_screeninfo vi;
	struct fb_fix_screeninfo fi;
	int fd = -1, w = 320, h = 240, bpp = 16, x, y, rc;
	uint8_t *raw, *row = NULL, *map = NULL, *dst;
	unsigned rm = 31, gm = 63, bm = 31;

	if (strcmp(fbdev, "demo")) {
		fd = open(fbdev, O_RDONLY);
		if (fd < 0 || ioctl(fd, FBIOGET_VSCREENINFO, &vi) || ioctl(fd, FBIOGET_FSCREENINFO, &fi)) return -1;
		w = vi.xres;
		h = vi.yres;
		bpp = vi.bits_per_pixel;
		if (bpp != 16 && bpp != 32) return -1;
		rm = (1u << vi.red.length) - 1;
		gm = (1u << vi.green.length) - 1;
		bm = (1u << vi.blue.length) - 1;
		row = malloc(fi.line_length);
#if REC_FB_MMAP
		map = mmap(NULL, fi.smem_len, PROT_READ, MAP_SHARED, fd, 0);
		if (map == MAP_FAILED) map = NULL;
#endif
		if (!row) return -1;
	}
	raw = malloc((size_t)h * (1 + 3 * (size_t)w));
	if (!raw) return -1;
	dst = raw;
	for (y = 0; y < h; y++) {
		*dst++ = 0;
		if (fd < 0) {                                   /* demo: a gradient */
			for (x = 0; x < w; x++) {
				*dst++ = (uint8_t)(x * 255 / w);
				*dst++ = (uint8_t)(y * 255 / h);
				*dst++ = (uint8_t)(((x >> 4) ^ (y >> 4)) & 1 ? 200 : 60);
			}
			continue;
		}
		if (map) memcpy(row, map + (size_t)(vi.yoffset + y) * fi.line_length, (size_t)w * (bpp / 8));
		else if (pread(fd, row, (size_t)w * (bpp / 8), (off_t)((size_t)(vi.yoffset + y) * fi.line_length)) !=
			 (ssize_t)((size_t)w * (bpp / 8)))
			memset(row, 0, (size_t)w * (bpp / 8));
		for (x = 0; x < w; x++) {
			uint32_t px = bpp == 16 ? ((const uint16_t *)row)[x] : ((const uint32_t *)row)[x];
			*dst++ = (uint8_t)(((px >> vi.red.offset) & rm) * 255 / rm);
			*dst++ = (uint8_t)(((px >> vi.green.offset) & gm) * 255 / gm);
			*dst++ = (uint8_t)(((px >> vi.blue.offset) & bm) * 255 / bm);
		}
	}
	rc = png_write_raw(out, w, h, raw);
	free(raw);
	free(row);
	if (fd >= 0) close(fd);
	return rc;
}

/* ---- input devices (read only: the keys still reach the apps) */
static int ev_open_all(int *fds, int max)
{
	DIR *d = opendir("/dev/input");
	struct dirent *e;
	int n = 0;
	if (!d) return 0;
	while ((e = readdir(d)) && n < max) {
		char path[300];
		unsigned char bits[EV_MAX / 8 + 1];
		int fd;
		if (strncmp(e->d_name, "event", 5)) continue;
		snprintf(path, sizeof path, "/dev/input/%s", e->d_name);
		fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0) continue;
		memset(bits, 0, sizeof bits);
		if (ioctl(fd, EVIOCGBIT(0, sizeof bits), bits) < 0 || !(bits[EV_KEY / 8] & (1 << (EV_KEY % 8)))) {
			close(fd);
			continue;
		}
		fds[n++] = fd;
	}
	closedir(d);
	return n;
}

static int key_is_down(const int *fds, int n, int code)
{
	unsigned char bits[KEY_MAX / 8 + 1];
	int i;
	for (i = 0; i < n; i++) {
		memset(bits, 0, sizeof bits);
		if (ioctl(fds[i], EVIOCGKEY(sizeof bits), bits) < 0) continue;
		if (bits[code / 8] & (1 << (code % 8))) return 1;
	}
	return 0;
}

static int in_list(const int *l, int n, int code)
{
	while (n--) if (*l++ == code) return 1;
	return 0;
}

static const char *const key_names[128] = {
	[1] = "Esc", [2] = "1", [3] = "2", [4] = "3", [5] = "4", [6] = "5", [7] = "6", [8] = "7", [9] = "8",
	[10] = "9", [11] = "0", [12] = "-", [13] = "=", [14] = "Backsp", [15] = "Tab", [16] = "Q", [17] = "W",
	[18] = "E", [19] = "R", [20] = "T", [21] = "Y", [22] = "U", [23] = "I", [24] = "O", [25] = "P",
	[26] = "[", [27] = "]", [28] = "Enter", [29] = "Ctrl", [30] = "A", [31] = "S", [32] = "D", [33] = "F",
	[34] = "G", [35] = "H", [36] = "J", [37] = "K", [38] = "L", [39] = ";", [40] = "'", [41] = "`",
	[42] = "Shift", [43] = "\\", [44] = "Z", [45] = "X", [46] = "C", [47] = "V", [48] = "B", [49] = "N",
	[50] = "M", [51] = ",", [52] = ".", [53] = "/", [54] = "RShift", [56] = "Menu", [57] = "Space",
	[59] = "F1", [60] = "F2", [61] = "F3", [62] = "F4", [63] = "F5", [64] = "F6", [65] = "F7", [66] = "F8",
	[67] = "F9", [68] = "F10", [87] = "F11", [88] = "F12", [102] = "Home", [103] = "Up", [105] = "Left",
	[106] = "Right", [107] = "End", [108] = "Down", [111] = "Del", [125] = "Super",
};

static void hk_text(const int *c, int n, char *out, size_t sz)
{
	int i;
	size_t o = 0;
	out[0] = 0;
	if (!n) { snprintf(out, sz, "not set"); return; }
	for (i = 0; i < n && o + 12 < sz; i++) {
		if (c[i] < 128 && key_names[c[i]]) o += (size_t)snprintf(out + o, sz - o, "%s%s", i ? "+" : "", key_names[c[i]]);
		else o += (size_t)snprintf(out + o, sz - o, "%skey%d", i ? "+" : "", c[i]);
	}
}

/* ---- the hotkey listener: ONE key combination starts and stops a capture */
static volatile sig_atomic_t g_reload, g_quit;
static void on_hup(int s) { (void)s; g_reload = 1; }
static void on_quit(int s) { (void)s; g_quit = 1; }

static void hk_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void hk_log(const char *fmt, ...)
{
	FILE *f = fopen(HK_LOG, "a");
	va_list ap;
	if (!f) return;
	va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	fputc('\n', f);
	fclose(f);
}

/* the same program in the background: its own session, no terminal */
static void spawn_self(char *const av[])
{
	pid_t p = fork();
	if (p < 0) return;
	if (p == 0) {
		int i;
		for (i = 3; i < 256; i++) close(i);
		execv("/proc/self/exe", av);
		_exit(127);
	}
}

/* ---- a short beep: the samples are made in memory and piped to aplay (if it is there):
 * 0 = start (high), 1 = stop (two lower ones). Nothing is written to a file. */
static void beep(int kind)
{
	enum { RATE = 48000, FR_BEEP = RATE * 12 / 100, FR_GAP = RATE * 6 / 100 };
	static int16_t buf[(FR_BEEP * 2 + FR_GAP) * 2];
	unsigned n = kind ? FR_BEEP * 2 + FR_GAP : FR_BEEP, i, period = kind ? 80 : 48;   /* ~600 / ~1000 Hz */
	int fd[2];
	pid_t p;
	if (!v_beep || pipe(fd)) return;
	for (i = 0; i < n; i++) {
		int on = !kind || i < FR_BEEP || i >= FR_BEEP + FR_GAP;
		int16_t v = on ? ((i / (period / 2)) & 1 ? 5000 : -5000) : 0;
		buf[i * 2] = buf[i * 2 + 1] = v;
	}
	p = fork();
	if (p < 0) { close(fd[0]); close(fd[1]); return; }
	if (p == 0) {
		int nul = open("/dev/null", O_RDWR);
		dup2(fd[0], 0);
		if (nul >= 0) { dup2(nul, 1); dup2(nul, 2); }
		for (i = 3; i < 256; i++) close((int)i);
		execlp("aplay", "aplay", "-q", "-t", "raw", "-f", "S16_LE", "-r", "48000", "-c", "2", "-", (char *)NULL);
		_exit(127);
	}
	close(fd[0]);
	signal(SIGPIPE, SIG_IGN);                      /* no aplay: the pipe is just closed */
	if (write(fd[1], buf, n * 4) < 0) { /* ignore */ }   /* about 23 KB: fits in the pipe, does not block */
	close(fd[1]);
}

/* ---- the GUI of the recorder (if it is open) */
static int proc_state(int pid)            /* 0 = no such process (or a zombie), else the state letter */
{
	char p[48], b[300], *c;
	FILE *f;
	int st = 0;
	snprintf(p, sizeof p, "/proc/%d/stat", pid);
	f = fopen(p, "r");
	if (!f) return 0;
	if (fgets(b, sizeof b, f) && (c = strrchr(b, ')')) && c[1] == ' ') st = c[2];
	fclose(f);
	return st == 'Z' ? 0 : st;
}

static int gui_pid(void)                   /* the open GUI, 0 if none */
{
	FILE *f = fopen(GUI_PID, "r");
	int pid = 0;
	if (!f) return 0;
	if (fscanf(f, "%d", &pid) != 1) pid = 0;
	fclose(f);
	return pid > 1 && proc_state(pid) ? pid : 0;
}

static int gui_in_front(void)              /* open and not frozen by e5-taskd */
{
	int pid = gui_pid();
	return pid && proc_state(pid) != 'T';
}

static int gui_close(void)                 /* asks it to leave; 1 if it was there */
{
	int pid = gui_pid(), i;
	if (!pid || proc_state(pid) == 'T') return 0;
	kill(pid, SIGTERM);
	for (i = 0; i < 40 && proc_state(pid); i++) usleep(50000);
	return 1;
}

static void gui_open(void)                 /* e5-taskd brings it to the front */
{
	pid_t p;
	if (gui_in_front()) return;
	p = fork();
	if (p == 0) {
		char exe[300];
		ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
		int nul = open("/dev/null", O_RDWR), i;
		if (n <= 0) _exit(127);
		exe[n] = 0;
		if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
		for (i = 3; i < 256; i++) close(i);
		execlp("e5-taskd", "e5-taskd", "-L", "-T", "Recorder", exe, (char *)NULL);
		_exit(127);
	}
}

static void hk_start_record(const char *fbdev)
{
	char a[6][256], au[4];
	char *av[10];
	int ram = v_ram;
	if (ram < 8) {                         /* auto: half of the free RAM, 16..48 MB */
		ram = (int)((free_ram() / 2) >> 20) & ~3;
		if (ram > 48) ram = 48;
		if (ram < 16) ram = 16;
	}
	next_file(outdir, "rec", ".fbz", a[4], sizeof a[4]);
	snprintf(a[0], sizeof a[0], "%d", fpslist[v_fi]);
	snprintf(a[1], sizeof a[1], "%d", v_secs);
	snprintf(a[2], sizeof a[2], "0");     /* started by a key: no delay */
	snprintf(a[3], sizeof a[3], "%d", ram);
	snprintf(a[5], sizeof a[5], "%s", fbdev);
	snprintf(au, sizeof au, "%d", v_audio);
	av[0] = (char *)"e5-recorder"; av[1] = (char *)"--record";
	av[2] = a[0]; av[3] = a[1]; av[4] = a[2]; av[5] = a[3]; av[6] = a[4]; av[7] = a[5]; av[8] = au; av[9] = NULL;
	spawn_self(av);
	hk_log("record -> %s", a[4]);
}

/* the key was pressed */
static long long hk_last;
static void hk_action(const char *fbdev)
{
	struct st s;
	long long t = now_ns();
	if (hk_last && t - hk_last < 1500000000LL) return;      /* a long press or a double press: once */
	hk_last = t;
	conf_load();                                            /* mode and options as they are now */
	if (read_state(&s) && is_running(&s) && kill(s.pid, 0) == 0) {
		if (!strcmp(s.state, "writing")) return;          /* too late, the card is being written */
		if (!strcmp(s.state, "stopped")) { gui_open(); return; }   /* waiting for save / discard */
		if (!strcmp(s.state, "waiting")) { kill(s.pid, SIGTERM); beep(1); return; }   /* still in the delay */
		kill(s.pid, SIGUSR2);                               /* stop, keep the frames */
		hk_log("record stop (pid %d)", s.pid);
		beep(1);
		usleep(500000);
		gui_open();                                         /* save or discard? */
		return;
	}
	if (gui_close()) usleep(500000);                        /* from inside the recorder: it minimizes */
	beep(0);
	if (v_mode == MODE_SHOT) {
		char name[300];
		usleep(250000);
		next_file(outdir, "shot", ".png", name, sizeof name);
		hk_log("shot %s: %s", name, take_shot(fbdev, name) ? "failed" : "ok");
	} else {
		usleep(300000);                                     /* the beep is over before the sound is taken */
		hk_start_record(fbdev);
	}
}

static int hotkeys_main(const char *fbdev)
{
	int fds[16], n, i, armed = 1;
	struct pollfd pf[16];
	struct sigaction sa;
	FILE *f;

	if (daemon(0, 0)) return 1;
	memset(&sa, 0, sizeof sa);
	sa.sa_handler = on_hup;                 /* no SA_RESTART: poll() wakes up */
	sigaction(SIGHUP, &sa, NULL);
	sa.sa_handler = on_quit;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	signal(SIGCHLD, SIG_IGN);
	f = fopen(HK_PID, "w");
	if (f) { fprintf(f, "%d\n", (int)getpid()); fclose(f); }
	conf_load();
	n = ev_open_all(fds, 16);
	if (!n) { hk_log("no input devices"); unlink(HK_PID); return 1; }
	for (i = 0; i < n; i++) { pf[i].fd = fds[i]; pf[i].events = POLLIN; }
	hk_log("hotkeys: %d devices, %d keys, mode %d, dir %s", n, n_cap, v_mode, outdir);

	while (!g_quit) {
		if (g_reload) {
			g_reload = 0;
			conf_load();
			armed = 1;
			if (!v_listen) break;
			hk_log("hotkeys reloaded: %d keys, mode %d, dir %s", n_cap, v_mode, outdir);
		}
		if (poll(pf, (nfds_t)n, -1) < 0) continue;
		for (i = 0; i < n; i++) {
			struct input_event ev;
			if (!(pf[i].revents & POLLIN)) continue;
			while (read(fds[i], &ev, sizeof ev) == (ssize_t)sizeof ev) {
				if (ev.type != EV_KEY) continue;
				if (ev.value == 1) {                       /* a press (2 = auto repeat: ignored) */
					if (n_cap && armed && in_list(hk_cap, n_cap, ev.code)) {
						int k, all = 1;
						for (k = 0; k < n_cap; k++) all &= key_is_down(fds, n, hk_cap[k]);
						if (all) {
							armed = 0;                 /* not again until a key of it is let go */
							hk_action(fbdev);
						}
					}
				} else if (ev.value == 0) {
					if (in_list(hk_cap, n_cap, ev.code)) armed = 1;
				}
			}
		}
	}
	unlink(HK_PID);
	return 0;
}

/* is the listener there? (its pid, else 0) */
static int hk_running(void)
{
	FILE *f = fopen(HK_PID, "r");
	int pid = 0;
	if (f) {
		if (fscanf(f, "%d", &pid) != 1) pid = 0;
		fclose(f);
	}
	return pid > 1 && proc_state(pid) ? pid : 0;
}

/* stop the listener */
static void hk_stop(void)
{
	int pid = hk_running(), i;
	if (!pid) return;
	kill(pid, SIGTERM);
	for (i = 0; i < 40 && proc_state(pid); i++) usleep(50000);
}

/* tell the listener about new settings; start it when there is something to listen for */
static void hk_notify(void)
{
	FILE *f = fopen(HK_PID, "r");
	int pid = 0;
	if (f) {
		if (fscanf(f, "%d", &pid) != 1) pid = 0;
		fclose(f);
	}
	if (pid > 1 && kill(pid, 0) == 0) {
		kill(pid, SIGHUP);
		return;
	}
	if (n_cap && v_listen) {
		char *av[] = { (char *)"e5-recorder", (char *)"--hotkeys", NULL };
		pid_t p = fork();
		if (p == 0) {
			int i;
			for (i = 3; i < 256; i++) close(i);
			execv("/proc/self/exe", av);
			_exit(127);
		}
		if (p > 0) waitpid(p, NULL, 0);      /* it forks into the background by itself */
	}
}

/* ------------------------------------------------------------------------------------ */
/* GUI (same look as e5-network)                                                           */
/* ------------------------------------------------------------------------------------ */
#define C_BG     0x0f141a
#define C_HEAD1  0x1e6fd0
#define C_HEAD2  0x13478a
#define C_ROW    0x1b2430
#define C_SEL    0x2196f3
#define C_TEXT   0xeceff1
#define C_DIM    0x8a97a6
#define C_GOOD   0x66bb6a
#define C_WARN   0xffb74d
#define C_BAD    0xef5350
#define C_BAR1   0x2b3646
#define C_BAR2   0x161d27
#define C_TRACK  0x3a4656

static lv_group_t *grp;
static lv_obj_t *sink, *lsk, *rsk, *head, *content;

static lv_obj_t *box(lv_obj_t *parent, int x, int y, int w, int h, uint32_t color)
{
	lv_obj_t *o = lv_obj_create(parent);
	lv_obj_set_scrollable(o, false);
	lv_obj_set_pos(o, x, y);
	lv_obj_set_size(o, w, h);
	lv_obj_set_style_bg_color(o, lv_color_hex(color), 0);
	lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(o, 0, 0);
	lv_obj_set_style_radius(o, 0, 0);
	lv_obj_set_style_pad_all(o, 0, 0);
	lv_obj_set_style_shadow_width(o, 0, 0);
	return o;
}

static lv_obj_t *text(lv_obj_t *parent, const char *t, const lv_font_t *f, uint32_t color, int x, int y)
{
	lv_obj_t *l = lv_label_create(parent);
	lv_label_set_text(l, t);
	lv_obj_set_style_text_font(l, f, 0);
	lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
	lv_obj_set_pos(l, x, y);
	return l;
}

static void softkeys(const char *left, const char *right)
{
	lv_label_set_text(lsk, left);
	lv_label_set_text(rsk, right);
}

static void pbar(int x, int y, int w, int h, int pct, uint32_t color)
{
	lv_obj_t *b = lv_bar_create(content);
	if (pct < 0) pct = 0;
	if (pct > 100) pct = 100;
	lv_obj_set_pos(b, x, y);
	lv_obj_set_size(b, w, h);
	lv_bar_set_range(b, 0, 100);
	lv_bar_set_value(b, pct, LV_ANIM_OFF);
	lv_obj_set_style_bg_color(b, lv_color_hex(C_TRACK), LV_PART_MAIN);
	lv_obj_set_style_bg_color(b, lv_color_hex(color), LV_PART_INDICATOR);
	lv_obj_set_style_radius(b, h / 2, LV_PART_MAIN);
	lv_obj_set_style_radius(b, h / 2, LV_PART_INDICATOR);
}

/* a list row inside `content` (content starts at y = 30 on the screen) */
static void row(int y, int h, int selected, const char *label, const char *value, uint32_t vcolor, uint32_t lcolor)
{
	lv_obj_t *r = box(content, 8, y, 304, h - 4, selected ? C_SEL : C_ROW), *l;
	lv_obj_set_style_radius(r, 8, 0);
	l = text(r, label, &lv_font_montserrat_16, lcolor ? lcolor : C_TEXT, 12, (h - 4 - 19) / 2);
	lv_obj_set_width(l, value ? 150 : 280);
	lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
	if (value) {
		l = text(r, value, &lv_font_montserrat_16, vcolor ? vcolor : (selected ? 0xffffff : C_WARN), 0, 0);
		lv_obj_align(l, LV_ALIGN_RIGHT_MID, -10, 0);
	}
}

/* ---------------------------------------------------------------- state */
enum { M_SET, M_STAT, M_CFG, M_PICK, M_LEARN };
enum { R_MODE, R_FPS, R_SECS, R_RAM, R_AUDIO, R_DELAY, R_GO, R_SET };
enum { C_DIR, C_KEY, C_LISTEN, C_BEEP, C_BACK, NCFG };
static int mode, sel, top, csel;
static int rowid[8], nrows;
static char fbdev_path[64];
static int fw = 320, fh = 240;
static lv_obj_t *head_info;
static volatile sig_atomic_t gui_quit;

static const char *const audio_names[] = { "Off", "Full", "Light" };

/* the rows of the main page depend on what is captured */
static void build_rows(void)
{
	nrows = 0;
	rowid[nrows++] = R_MODE;
	if (v_mode == MODE_VIDEO) {              /* a screenshot has no options: the capture key does it */
		rowid[nrows++] = R_FPS;
		rowid[nrows++] = R_SECS;
		rowid[nrows++] = R_RAM;
		rowid[nrows++] = R_AUDIO;
		rowid[nrows++] = R_DELAY;
		rowid[nrows++] = R_GO;
	}
	rowid[nrows++] = R_SET;
	if (sel >= nrows) sel = nrows - 1;
}

static long long ram_max(void)
{
	long long m = (free_ram() * 3 / 4) >> 20;
	return m < 8 ? 8 : m;
}

static void softkeys_for_set(void)
{
	int id = rowid[sel];
	softkeys(id == R_GO ? "Record" : id == R_SET ? "Open" : "Change", "Exit");
}

static void render_set(void)
{
	char v[64], line[40];
	long long avail = free_ram(), maxram = ram_max();
	int i, y;

	if (v_ram < 0) {                    /* default: half of the free RAM */
		v_ram = (int)((avail / 2) >> 20) & ~3;
		if (v_ram < 8) v_ram = 8;
	}
	if (v_ram > maxram) v_ram = (int)maxram;
	if (sel < top) top = sel;
	if (sel > top + 5) top = sel - 5;
	if (nrows <= 6) top = 0;

	lv_obj_clean(content);
	for (i = top; i < nrows && i < top + 6; i++) {
		int on = sel == i;
		y = 4 + (i - top) * 28;
		switch (rowid[i]) {
		case R_MODE:
			snprintf(v, sizeof v, on ? "< %s >" : "%s", v_mode == MODE_VIDEO ? "Video" : "Screenshot");
			row(y, 28, on, "Capture", v, 0, 0);
			break;
		case R_FPS:
			snprintf(v, sizeof v, on ? "< %d fps >" : "%d fps", fpslist[v_fi]);
			row(y, 28, on, "Frame rate", v, 0, 0);
			break;
		case R_SECS:
			snprintf(v, sizeof v, on ? "< %d s >" : "%d s", v_secs);
			row(y, 28, on, "Max length", v, 0, 0);
			break;
		case R_RAM:
			snprintf(v, sizeof v, on ? "< %d MB >" : "%d MB", v_ram);
			row(y, 28, on, "RAM budget", v, 0, 0);
			break;
		case R_AUDIO:
			snprintf(v, sizeof v, on ? "< %s >" : "%s", audio_names[v_audio]);
			row(y, 28, on, "Audio", v, 0, 0);
			break;
		case R_DELAY:
			snprintf(v, sizeof v, on ? "< %d s >" : "%d s", v_delay);
			row(y, 28, on, "Start delay", v, 0, 0);
			break;
		case R_GO:
			{
				lv_obj_t *d;
				row(y, 28, on, "Start recording", NULL, 0, on ? 0xffffff : C_GOOD);
				d = box(content, 290, y + 9, 10, 10, C_BAD);                 /* a red record dot */
				lv_obj_set_style_radius(d, 5, 0);
			}
			break;
		case R_SET:
			row(y, 28, on, "Settings", "...", 0, 0);
			break;
		}
	}
	if (v_mode == MODE_SHOT) {
		lv_obj_t *l = text(content, n_cap ? "The capture key takes the screenshot, in any app." :
				   "Set the capture key in Settings: it takes the screenshot, in any app.",
				   &lv_font_montserrat_12, n_cap ? C_DIM : C_WARN, 12, 70);
		lv_obj_set_width(l, 296);
		lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
	}
	if (nrows > 6) {                      /* where we are in the list */
		box(content, 316, 4, 2, 168, C_BAR1);
		box(content, 316, 4 + top * 168 / nrows, 2, 6 * 168 / nrows, C_DIM);
	}
	snprintf(line, sizeof line, "free %lld MB", avail >> 20);
	lv_label_set_text(head_info, line);
	softkeys_for_set();
}

/* ---------------------------------------------------------------- settings page */
static void short_path(const char *p, char *out, size_t n)
{
	size_t len = strlen(p);
	if (len + 1 <= 22 || n < 24) snprintf(out, n, "%s", p);
	else snprintf(out, n, "..%s", p + len - 20);
}

static void render_cfg(void)
{
	char v[64], d[48];
	lv_obj_t *l;
	lv_obj_clean(content);
	short_path(outdir, d, sizeof d);
	row(4, 28, csel == C_DIR, "Save folder", d, 0, 0);
	hk_text(hk_cap, n_cap, v, sizeof v);
	row(32, 28, csel == C_KEY, "Capture key", v, n_cap ? C_GOOD : C_DIM, 0);
	row(60, 28, csel == C_LISTEN, "Key listener", hk_running() ? "Running" : "Stopped", hk_running() ? C_GOOD : C_WARN, 0);
	row(88, 28, csel == C_BEEP, "Beep", v_beep ? "On" : "Off", 0, 0);
	row(116, 28, csel == C_BACK, "Back", NULL, 0, 0);
	l = text(content, "The app in front also gets the capture key. Backspace clears it.",
		 &lv_font_montserrat_12, C_DIM, 12, 148);
	lv_obj_set_width(l, 296);
	lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
	lv_label_set_text(head_info, "Settings");
	softkeys(csel == C_DIR ? "Choose" : csel == C_KEY ? "Set key" : csel == C_LISTEN ? (hk_running() ? "Stop" : "Start") :
		 csel == C_BEEP ? "Change" : "OK", "Back");
}

/* ---------------------------------------------------------------- folder browser */
#define PK_MAX 300
static char pk_dir[300], pk_name[PK_MAX][64];
static int pk_n, pk_sel, pk_top;

static int pk_cmp(const void *a, const void *b) { return strcasecmp(a, b); }

static void pk_up(void)
{
	char *s = strrchr(pk_dir, '/');
	if (!s) return;
	if (s == pk_dir) pk_dir[1] = 0; else *s = 0;
}

static void pk_load(void)
{
	DIR *d;
	struct dirent *de;
	int first;
	pk_n = 0;
	if (strcmp(pk_dir, "/")) snprintf(pk_name[pk_n++], sizeof pk_name[0], "..");
	first = pk_n;
	d = opendir(pk_dir);
	while (d && (de = readdir(d)) && pk_n < PK_MAX) {
		char full[400];
		struct stat st;
		if (de->d_name[0] == '.') continue;                 /* hidden ones and . .. out */
		snprintf(full, sizeof full, "%s/%s", strcmp(pk_dir, "/") ? pk_dir : "", de->d_name);
		if (stat(full, &st) || !S_ISDIR(st.st_mode)) continue;
		snprintf(pk_name[pk_n++], sizeof pk_name[0], "%s", de->d_name);
	}
	if (d) closedir(d);
	qsort(pk_name[first], (size_t)(pk_n - first), sizeof pk_name[0], pk_cmp);
	pk_sel = pk_top = 0;
}

static void render_pick(void)
{
	int i;
	lv_obj_t *l;
	lv_obj_clean(content);
	l = text(content, pk_dir, &lv_font_montserrat_12, C_DIM, 8, 3);
	lv_obj_set_width(l, 304);
	lv_label_set_long_mode(l, LV_LABEL_LONG_DOT);
	if (pk_sel < pk_top) pk_top = pk_sel;
	if (pk_sel > pk_top + 5) pk_top = pk_sel - 5;
	if (!pk_n) text(content, "(no folders here)", &lv_font_montserrat_12, C_DIM, 12, 40);
	for (i = pk_top; i < pk_n && i < pk_top + 6; i++) {
		char nm[100];
		snprintf(nm, sizeof nm, "%s  %s", LV_SYMBOL_DIRECTORY, pk_name[i]);
		row(20 + (i - pk_top) * 26, 26, i == pk_sel, nm, NULL, 0, 0);
	}
	lv_label_set_text(head_info, "Save folder");
	softkeys("Use this", "Cancel");
}

static void pick_open(void)
{
	struct stat st;
	snprintf(pk_dir, sizeof pk_dir, "%s", outdir);
	while (strlen(pk_dir) > 1 && (stat(pk_dir, &st) || !S_ISDIR(st.st_mode))) pk_up();
	pk_load();
	mode = M_PICK;
	render_pick();
}

/* ---- learning the key combination: hold the keys together, then let go */
static int lrn_fds[16], lrn_n, lrn_codes[HK_MAX], lrn_nc, lrn_down, lrn_ticks;

static void render_learn(void)
{
	char v[64], line[160];
	lv_obj_clean(content);
	text(content, "Capture key", &lv_font_montserrat_16, C_TEXT, 12, 8);
	text(content, "Hold the keys together, then let go.\nEsc alone cancels.", &lv_font_montserrat_12, C_WARN, 12, 36);
	hk_text(lrn_codes, lrn_nc, v, sizeof v);
	snprintf(line, sizeof line, "%s", lrn_nc ? v : "...");
	text(content, line, &lv_font_montserrat_16, C_GOOD, 12, 84);
	softkeys("", "");
}

static void learn_end(int store)
{
	int i;
	for (i = 0; i < lrn_n; i++) close(lrn_fds[i]);
	lrn_n = 0;
	if (store) {
		memcpy(hk_cap, lrn_codes, sizeof lrn_codes);
		n_cap = lrn_nc;
		v_listen = 1;                       /* a new key: the listener should be there */
		conf_save();
		hk_notify();
	}
	mode = M_CFG;
	render_cfg();
}

static void learn_start(void)
{
	lrn_nc = lrn_down = lrn_ticks = 0;
	lrn_n = ev_open_all(lrn_fds, 16);
	if (!lrn_n) return;
	mode = M_LEARN;
	render_learn();
}

static void learn_poll(void)
{
	int i, changed = 0;
	for (i = 0; i < lrn_n; i++) {
		struct input_event ev;
		while (read(lrn_fds[i], &ev, sizeof ev) == (ssize_t)sizeof ev) {
			if (ev.type != EV_KEY) continue;
			if (ev.value == 1) {
				lrn_down++;
				if (lrn_nc < HK_MAX && !in_list(lrn_codes, lrn_nc, ev.code)) {
					lrn_codes[lrn_nc++] = ev.code;
					changed = 1;
				}
			} else if (ev.value == 0 && lrn_down > 0) {
				lrn_down--;
			}
		}
	}
	if (lrn_nc && lrn_down <= 0) {          /* all keys are up again */
		learn_end(!(lrn_nc == 1 && lrn_codes[0] == KEY_ESC));
		return;
	}
	if (changed) render_learn();
	if (++lrn_ticks > 400) learn_end(0);    /* 20 s: give up */
}

/* ---------------------------------------------------------------- status of a capture */
static struct st stt;
static int stat_run, stat_n;
static char stat_sig[160];

static void render_stat(void)
{
	char line[160];
	const struct st *s = &stt;
	int pct = 0, rampct = 0, y = 0;
	const char *items[3];
	uint32_t lc[3] = { 0, 0, 0 };
	int k, nitems, showram = 0;
	lv_obj_t *l;

	if (s->budget > 0) rampct = (int)((long long)s->used * 100 / s->budget);
	lv_obj_clean(content);
	lv_label_set_text(head_info, "");
	if (!strcmp(s->state, "waiting")) {
		snprintf(line, sizeof line, "Starting in %d s", s->done);
		pct = s->total ? (s->total - s->done) * 100 / s->total : 0;
		text(content, line, &lv_font_montserrat_16, C_TEXT, 12, 6);
		text(content, "Start the app you want to record now", &lv_font_montserrat_12, C_WARN, 12, 28);
		pbar(12, 50, 296, 12, pct, C_WARN);
	} else if (!strcmp(s->state, "recording")) {
		snprintf(line, sizeof line, "Recording: %d / %d frames", s->done, s->total);
		pct = s->total ? s->done * 100 / s->total : 0;
		text(content, line, &lv_font_montserrat_16, C_TEXT, 12, 6);
		pbar(12, 30, 296, 12, pct, C_BAD);
		showram = 1;
	} else if (!strcmp(s->state, "stopped")) {
		snprintf(line, sizeof line, "Stopped: %d frames kept", s->done);
		text(content, line, &lv_font_montserrat_16, C_TEXT, 12, 6);
		text(content, "Save it to the card, or discard it?", &lv_font_montserrat_12, C_WARN, 12, 28);
		snprintf(line, sizeof line, "RAM %d.%d / %d MB", s->used / 1024, (s->used % 1024) * 10 / 1024,
			 s->budget / 1024);
		text(content, line, &lv_font_montserrat_12, C_DIM, 12, 46);
		pbar(12, 64, 296, 8, rampct, rampct > 90 ? C_BAD : C_SEL);
		if (s->audio == 1) text(content, "Sound: on", &lv_font_montserrat_12, C_GOOD, 12, 76);
	} else if (!strcmp(s->state, "writing")) {
		snprintf(line, sizeof line, "Writing to the card... %d%%", s->done);
		text(content, line, &lv_font_montserrat_16, C_TEXT, 12, 6);
		pbar(12, 30, 296, 12, s->done, C_SEL);
	} else if (!strcmp(s->state, "done")) {
		snprintf(line, sizeof line, "Saved %s", base_name(s->file));
		text(content, line, &lv_font_montserrat_16, C_GOOD, 12, 6);
		pbar(12, 30, 296, 12, 100, C_GOOD);
		snprintf(line, sizeof line, "%d of %d frames, real rate %.2f fps", s->done, s->total, s->fps);
		text(content, line, &lv_font_montserrat_12, C_WARN, 12, 50);
		snprintf(line, sizeof line, "late frames: %d", s->late);
		text(content, line, &lv_font_montserrat_12, C_DIM, 12, 68);
		y = 86;
		if (s->audio == 1) {
			char wav[300];
			wav_path(s->file, wav, sizeof wav);
			snprintf(line, sizeof line, "Sound: %s", base_name(wav));
			text(content, line, &lv_font_montserrat_12, C_GOOD, 12, y);
			y += 18;
		} else if (s->audio == 2) {
			text(content, "No sound: e5-audiod was not running", &lv_font_montserrat_12, C_WARN, 12, y);
			y += 18;
		}
		if (s->done < s->total) {
			text(content, rampct >= 97 ? "Stopped: RAM budget full" : "Stopped early",
			     &lv_font_montserrat_12, C_WARN, 12, y);
			y += 18;
		}
		text(content, "Convert on the PC: fbz2mp4.py", &lv_font_montserrat_12, C_DIM, 12, y);
	} else {
		snprintf(line, sizeof line, "Failed: %s", s->file);
		text(content, line, &lv_font_montserrat_16, C_BAD, 12, 6);
	}
	if (showram) {
		snprintf(line, sizeof line, "RAM %d.%d / %d MB", s->used / 1024, (s->used % 1024) * 10 / 1024,
			 s->budget / 1024);
		text(content, line, &lv_font_montserrat_12, C_WARN, 12, 50);
		snprintf(line, sizeof line, "late: %d", s->late);
		l = text(content, line, &lv_font_montserrat_12, C_DIM, 0, 50);
		lv_obj_align(l, LV_ALIGN_TOP_RIGHT, -12, 50);
		pbar(12, 68, 296, 8, rampct, rampct > 90 ? C_BAD : C_SEL);
		if (s->audio) {
			text(content, s->audio == 1 ? "Sound: on" : "Sound: e5-audiod is not running", &lv_font_montserrat_12,
			     s->audio == 1 ? C_GOOD : C_WARN, 12, 78);
		}
	}

	if (!stat_run) {
		nitems = 1;
		items[0] = "OK";
	} else if (!strcmp(s->state, "writing")) {
		nitems = 1;
		items[0] = "Close (keeps writing)";
	} else if (!strcmp(s->state, "stopped")) {
		nitems = 3;
		items[0] = "Save";
		items[1] = "Discard";
		items[2] = "Close (keeps waiting)";
		lc[1] = C_BAD;
	} else {
		nitems = 3;
		items[0] = "Stop and save";
		items[1] = "Abort (discard)";
		items[2] = "Close (keeps recording)";
		lc[1] = C_BAD;
	}
	stat_n = nitems;
	if (sel >= nitems) sel = 0;
	for (k = 0; k < nitems; k++)
		row(176 - (nitems - k) * 28, 28, k == sel, items[k], NULL, 0, k == sel ? 0xffffff : lc[k]);
	softkeys("Select", stat_run ? "Close" : "OK");
}

static void stat_refresh(int force)
{
	struct st s;
	char sig[160];
	if (!read_state(&s)) {
		if (mode == M_STAT) { mode = M_SET; sel = 0; render_set(); }
		return;
	}
	stat_run = is_running(&s);
	if (stat_run && kill(s.pid, 0) < 0 && errno != EPERM) {      /* the process is gone */
		strcpy(s.state, "error");
		strcpy(s.file, "died");
		stat_run = 0;
	}
	snprintf(sig, sizeof sig, "%s %d %d %d %d %d %d %d", s.state, s.done, s.total, s.late, s.used, s.budget, sel, (int)(s.fps * 100));
	if (!force && !strcmp(sig, stat_sig)) { stt = s; return; }
	memcpy(stat_sig, sig, sizeof stat_sig);
	stt = s;
	render_stat();
}

/* ---------------------------------------------------------------- start things in the background */
static void start_rec(void)
{
	struct rec r;
	char a[7][256];
	char *av[10];
	pid_t p;

	memset(&r, 0, sizeof r);
	r.fps = fpslist[v_fi];
	r.secs = v_secs;
	r.delay = v_delay;
	r.ram_mb = v_ram;
	r.audio = v_audio;
	snprintf(r.fbdev, sizeof r.fbdev, "%s", fbdev_path);
	next_file(outdir, "rec", ".fbz", r.out, sizeof r.out);
	snprintf(a[0], sizeof a[0], "%d", r.fps);
	snprintf(a[1], sizeof a[1], "%d", r.secs);
	snprintf(a[2], sizeof a[2], "%d", r.delay);
	snprintf(a[3], sizeof a[3], "%d", r.ram_mb);
	snprintf(a[4], sizeof a[4], "%s", r.out);
	snprintf(a[5], sizeof a[5], "%s", r.fbdev);
	snprintf(a[6], sizeof a[6], "%d", r.audio);
	av[0] = (char *)"e5-recorder"; av[1] = (char *)"--record";
	av[2] = a[0]; av[3] = a[1]; av[4] = a[2]; av[5] = a[3]; av[6] = a[4]; av[7] = a[5]; av[8] = a[6]; av[9] = NULL;

	conf_save();
	p = fork();
	if (p < 0) return;
	if (p > 0) exit(0);                  /* GMenU2X comes back; the recorder carries on in the background */
	{
		int i;
		for (i = 3; i < 256; i++) close(i);       /* the screen and the keypad */
	}
	execv("/proc/self/exe", av);
	_exit(record_main(&r));              /* no /proc: record from this copy */
}

/* ---------------------------------------------------------------- keys */
static void adjust(int id, int d)
{
	long long maxram = ram_max();
	if (id == R_MODE) {
		v_mode = v_mode == MODE_VIDEO ? MODE_SHOT : MODE_VIDEO;
		build_rows();
	} else if (id == R_FPS) {
		v_fi += d;
		if (v_fi < 0) v_fi = 0;
		if (v_fi >= NFPS) v_fi = NFPS - 1;
	} else if (id == R_SECS) {
		int ref = v_secs + (d < 0 ? -1 : 0);
		int step = ref >= 120 ? 15 : ref >= 30 ? 5 : 1;
		v_secs += d * step;
		if (v_secs < 1) v_secs = 1;
		if (v_secs > 600) v_secs = 600;
	} else if (id == R_RAM) {
		v_ram += d * 4;
		if (v_ram < 8) v_ram = 8;
		if (v_ram > maxram) v_ram = (int)maxram;
	} else if (id == R_DELAY) {
		v_delay += d;
		if (v_delay < 0) v_delay = 0;
		if (v_delay > 30) v_delay = 30;
	} else if (id == R_AUDIO) {
		v_audio = (v_audio + d + 3) % 3;
	}
	conf_save();                       /* the hotkey listener reads the same file */
}

static void ui_key(lv_event_t *e)
{
	uint32_t k = lv_event_get_key(e);
	int ok = k == LV_KEY_ENTER || k == LV_KEY_HOME, back = k == LV_KEY_ESC;

	LVA_LOG("key %u mode %d", (unsigned)k, mode);
	if (mode == M_LEARN) return;                       /* it reads the keys itself */
	if (mode == M_SET) {
		int id = rowid[sel];
		if (back) { conf_save(); exit(0); }
		if (k == LV_KEY_UP) sel = (sel + nrows - 1) % nrows;
		else if (k == LV_KEY_DOWN) sel = (sel + 1) % nrows;
		else if (k == LV_KEY_LEFT && id < R_GO) adjust(id, -1);
		else if (k == LV_KEY_RIGHT && id < R_GO) adjust(id, 1);
		else if (ok && id < R_GO) adjust(id, 1);
		else if (ok && id == R_GO) start_rec();
		else if (ok && id == R_SET) { conf_save(); mode = M_CFG; csel = 0; render_cfg(); return; }
		else return;
		render_set();
		return;
	}
	if (mode == M_CFG) {
		if (back || (ok && csel == C_BACK)) { mode = M_SET; sel = nrows - 1; render_set(); return; }
		if (k == LV_KEY_UP) csel = (csel + NCFG - 1) % NCFG;
		else if (k == LV_KEY_DOWN) csel = (csel + 1) % NCFG;
		else if (ok && csel == C_DIR) { pick_open(); return; }
		else if (ok && csel == C_KEY) { learn_start(); return; }
		else if ((ok || k == LV_KEY_LEFT || k == LV_KEY_RIGHT) && csel == C_LISTEN) {
			if (hk_running()) { v_listen = 0; conf_save(); hk_stop(); }
			else { v_listen = 1; conf_save(); hk_notify(); usleep(300000); }
		}
		else if ((ok || k == LV_KEY_LEFT || k == LV_KEY_RIGHT) && csel == C_BEEP) { v_beep = !v_beep; conf_save(); }
		else if ((k == LV_KEY_BACKSPACE || k == LV_KEY_DEL) && csel == C_KEY) { n_cap = 0; conf_save(); hk_notify(); }
		else return;
		render_cfg();
		return;
	}
	if (mode == M_PICK) {
		if (back) { mode = M_CFG; render_cfg(); return; }
		if (k == LV_KEY_HOME) {                                    /* use this folder */
			struct stat st;
			if (!stat(pk_dir, &st) && S_ISDIR(st.st_mode)) {
				snprintf(outdir, sizeof outdir, "%s", pk_dir);
				conf_save();
				hk_notify();
			}
			mode = M_CFG;
			render_cfg();
			return;
		}
		if (k == LV_KEY_UP && pk_n) pk_sel = (pk_sel + pk_n - 1) % pk_n;
		else if (k == LV_KEY_DOWN && pk_n) pk_sel = (pk_sel + 1) % pk_n;
		else if ((k == LV_KEY_LEFT || k == LV_KEY_BACKSPACE) && strcmp(pk_dir, "/")) { pk_up(); pk_load(); }
		else if (k == LV_KEY_ENTER && pk_n) {
			if (!strcmp(pk_name[pk_sel], "..")) pk_up();
			else {
				size_t n = strlen(pk_dir);
				snprintf(pk_dir + n, sizeof pk_dir - n, "%s%s", n > 1 ? "/" : "", pk_name[pk_sel]);
			}
			pk_load();
		} else return;
		render_pick();
		return;
	}
	/* status page */
	if (back) {
		if (!stat_run) { unlink(STATE_FILE); mode = M_SET; sel = 0; render_set(); return; }
		exit(0);
	}
	if (k == LV_KEY_UP && sel > 0) sel--;
	else if (k == LV_KEY_DOWN && sel < stat_n - 1) sel++;
	else if (ok) {
		if (!stat_run) { unlink(STATE_FILE); mode = M_SET; sel = 0; render_set(); return; }
		if (!strcmp(stt.state, "writing")) exit(0);
		if (sel == 0) kill(stt.pid, SIGUSR1);
		else if (sel == 1) kill(stt.pid, SIGTERM);
		else exit(0);
	} else {
		return;
	}
	stat_refresh(1);
}

static void on_gui_term(int sg) { (void)sg; gui_quit = 1; }
static void gui_unpid(void) { unlink(GUI_PID); }

static void tick(lv_timer_t *t)
{
	(void)t;
	if (gui_quit) exit(0);                 /* the hotkey wants the screen */
	if (mode == M_STAT) stat_refresh(0);
}

static void learn_tick(lv_timer_t *t)
{
	(void)t;
	if (mode == M_LEARN) learn_poll();
}

int main(int argc, char **argv)
{
	int i;
	const char *home = getenv("HOME");

	memset(fbdev_path, 0, sizeof fbdev_path);
#ifdef TARGET_SDL
	snprintf(fbdev_path, sizeof fbdev_path, "demo");
#else
	snprintf(fbdev_path, sizeof fbdev_path, "/dev/fb0");
#endif
	snprintf(outdir, sizeof outdir, "%s", home && home[0] == '/' ? home : "/sd");

	/* the background recorder: e5-recorder --record FPS SECS DELAY RAM_MB OUTFILE FBDEV [AUDIO] */
	if ((argc == 8 || argc == 9) && !strcmp(argv[1], "--record")) {
		struct rec r;
		memset(&r, 0, sizeof r);
		r.fps = atoi(argv[2]);
		r.secs = atoi(argv[3]);
		r.delay = atoi(argv[4]);
		r.ram_mb = atoi(argv[5]);
		snprintf(r.out, sizeof r.out, "%s", argv[6]);
		snprintf(r.fbdev, sizeof r.fbdev, "%s", argv[7]);
		r.audio = argc == 9 ? atoi(argv[8]) : 0;
		if (r.audio < 0 || r.audio > AUD_LIGHT) r.audio = 0;
		if (r.fps < 1) r.fps = 1;
		return record_main(&r);
	}
	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-d") && i + 1 < argc) snprintf(outdir, sizeof outdir, "%s", argv[++i]);
		else if (!strcmp(argv[i], "-f") && i + 1 < argc) snprintf(fbdev_path, sizeof fbdev_path, "%s", argv[++i]);
		else if (!strcmp(argv[i], "-F") && i + 1 < argc) i++;           /* font: not needed */
	}
#ifdef TARGET_SDL
	if (!strcmp(outdir, "/sd")) snprintf(outdir, sizeof outdir, "/tmp");
#endif
	conf_load();                      /* the folder chosen in Settings wins over -d */
	build_rows();
	/* the hotkey listener: e5-recorder --hotkeys [-d DIR] [-f FBDEV] */
	if (argc >= 2 && !strcmp(argv[1], "--hotkeys"))
		return hotkeys_main(fbdev_path);
	if (strcmp(fbdev_path, "demo")) fb_size(fbdev_path, &fw, &fh);

	{
		FILE *pf = fopen(GUI_PID, "w");              /* the listener looks for us here */
		if (pf) { fprintf(pf, "%d\n", (int)getpid()); fclose(pf); }
		atexit(gui_unpid);
		signal(SIGTERM, on_gui_term);
	}
	if (lva_init(1, argv, &grp) < 0)         /* our own switches are not the framebuffer / keypad arguments */
		return 1;
	{
		lv_obj_t *scr = lv_screen_active(), *bar;
		lv_obj_set_scrollable(scr, false);
		lv_obj_set_style_bg_color(scr, lv_color_hex(C_BG), 0);
		lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
		head = box(scr, 0, 0, 320, 30, C_HEAD1);
		lv_obj_set_style_bg_grad_color(head, lv_color_hex(C_HEAD2), 0);
		lv_obj_set_style_bg_grad_dir(head, LV_GRAD_DIR_VER, 0);
		text(head, "Screen recorder", &lv_font_montserrat_16, 0xffffff, 10, 5);
		head_info = text(head, "", &lv_font_montserrat_12, 0xcfd8dc, 0, 0);
		lv_obj_align(head_info, LV_ALIGN_RIGHT_MID, -10, 0);
		content = box(scr, 0, 30, 320, 178, C_BG);
		bar = box(scr, 0, 208, 320, 32, C_BAR1);
		lv_obj_set_style_bg_grad_color(bar, lv_color_hex(C_BAR2), 0);
		lv_obj_set_style_bg_grad_dir(bar, LV_GRAD_DIR_VER, 0);
		lsk = text(bar, "Change", &lv_font_montserrat_16, 0xffffff, 12, 6);
		rsk = text(bar, "Exit", &lv_font_montserrat_16, 0xffffff, 0, 6);
		lv_obj_align(rsk, LV_ALIGN_TOP_RIGHT, -12, 6);
		sink = lv_obj_create(scr);
		lv_obj_set_size(sink, 1, 1);
		lv_obj_set_style_opa(sink, LV_OPA_TRANSP, 0);
		lv_group_add_obj(grp, sink);
		lv_obj_add_event_cb(sink, ui_key, LV_EVENT_KEY, NULL);
		lv_group_focus_obj(sink);
	}
	/* a capture is running, or finished since the last time: show it first */
	if (read_state(&stt)) {
		mode = M_STAT;
		stat_refresh(1);
	} else {
		mode = M_SET;
		render_set();
	}
	/* the listener starts at boot; if it is not there yet (first use), start it */
	if (n_cap) {                      /* opening the recorder always brings the key listener up */
		v_listen = 1;
		hk_notify();
	}
	lv_timer_create(tick, 250, NULL);
	lv_timer_create(learn_tick, 50, NULL);
	lva_loop();
	return 0;
}
