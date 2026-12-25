/* libclip.h: the clipboard of the E5, for every program. Text only (UTF-8), no daemon.
 *
 * ONE file in RAM, /tmp/e5-clip.bin, replaced as a whole (write a new file, rename it over the old one),
 * so a reader always sees a complete clipboard and a program that is stopped in the background (e5-taskd
 * freezes them) can never block another one.
 *
 *   file = header (16 bytes, little endian): "E5CB", u16 version (1), u16 count, u32 seq, u32 0
 *          then `count` items, newest first: u32 length, then the text (UTF-8, no NUL)
 *
 *   clip_set(text, len)        put text in the clipboard (the old one goes to the history); 0 = ok
 *   clip_get(buf, max)         the text (NUL terminated, cut on a character boundary); returns its length
 *   clip_hist(i, buf, max)     item i: 0 = the current one, 1 = the one before ...; -1 if there is none
 *   clip_seq()                 changes every time something is copied (to notice it)
 *   clip_clear()               empty it and the history
 * Texts are at most CLIP_MAX bytes, CLIP_HIST items are kept. Passwords must not be copied (the caller
 * decides). Override the file with E5_CLIP_FILE (for tests).
 */
#ifndef LIBCLIP_H
#define LIBCLIP_H
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/stat.h>

#define CLIP_MAX  32768
#define CLIP_HIST 8
#define CLIP_MAGIC "E5CB"

typedef struct {
	unsigned seq, count;
	uint32_t len[CLIP_HIST];
	const uint8_t *txt[CLIP_HIST];
	uint8_t *mem;                       /* the whole file, owns txt[] */
} clip_t;

static inline const char *clip_file(void)
{
	const char *d = getenv("E5_CLIP_FILE");
	return d && d[0] == '/' ? d : "/tmp/e5-clip.bin";
}

static inline uint32_t clip_rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static inline void clip_wr32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }

/* read and check the file; an empty / missing / damaged file is an empty clipboard */
static inline void clip_load(clip_t *c)
{
	int fd;
	struct stat st;
	size_t off = 16, n;
	unsigned i, count;
	memset(c, 0, sizeof *c);
	fd = open(clip_file(), O_RDONLY);
	if (fd < 0) return;
	if (fstat(fd, &st) < 0 || st.st_size < 16 || st.st_size > 16 + CLIP_HIST * (CLIP_MAX + 4)) { close(fd); return; }
	n = (size_t)st.st_size;
	c->mem = (uint8_t *)malloc(n);
	if (!c->mem) { close(fd); return; }
	{
		size_t got = 0;
		ssize_t r;
		while (got < n && (r = read(fd, c->mem + got, n - got)) > 0) got += (size_t)r;
		n = got;
	}
	close(fd);
	if (n < 16 || memcmp(c->mem, CLIP_MAGIC, 4) || c->mem[4] != 1 || c->mem[5] != 0) { free(c->mem); c->mem = NULL; return; }
	count = c->mem[6] | c->mem[7] << 8;
	c->seq = clip_rd32(c->mem + 8);
	if (count > CLIP_HIST) count = CLIP_HIST;
	for (i = 0; i < count; i++) {
		uint32_t len;
		if (off + 4 > n) break;
		len = clip_rd32(c->mem + off);
		off += 4;
		if (len > CLIP_MAX || off + len > n) break;
		c->len[i] = len;
		c->txt[i] = c->mem + off;
		off += len;
		c->count = i + 1;
	}
}

static inline void clip_free(clip_t *c) { free(c->mem); c->mem = NULL; }

/* write items (newest first) as the new file */
static inline int clip_store(unsigned seq, unsigned count, const uint8_t *const *txt, const uint32_t *len)
{
	char tmp[300];
	uint8_t h[16], l[4];
	FILE *f;
	unsigned i;
	snprintf(tmp, sizeof tmp, "%s.new", clip_file());
	f = fopen(tmp, "wb");
	if (!f) return -1;
	chmod(tmp, 0600);
	memset(h, 0, sizeof h);
	memcpy(h, CLIP_MAGIC, 4);
	h[4] = 1;
	h[6] = (uint8_t)count;
	h[7] = (uint8_t)(count >> 8);
	clip_wr32(h + 8, seq);
	if (fwrite(h, 1, 16, f) != 16) goto bad;
	for (i = 0; i < count; i++) {
		clip_wr32(l, len[i]);
		if (fwrite(l, 1, 4, f) != 4 || (len[i] && fwrite(txt[i], 1, len[i], f) != len[i])) goto bad;
	}
	if (fclose(f)) { unlink(tmp); return -1; }
	if (rename(tmp, clip_file()) < 0) { unlink(tmp); return -1; }
	return 0;
bad:
	fclose(f);
	unlink(tmp);
	return -1;
}

static inline int clip_item(int i, char *buf, size_t max)
{
	clip_t c;
	size_t len;
	clip_load(&c);
	if (max == 0) { clip_free(&c); return -1; }
	if (i < 0 || (unsigned)i >= c.count) { clip_free(&c); buf[0] = 0; return -1; }
	len = c.len[i];
	if (len + 1 > max) {                              /* cut: not in the middle of a character */
		size_t k;
		int need;
		len = max - 1;
		if (len > 0) {
			k = len - 1;
			while (k > 0 && (c.txt[i][k] & 0xC0) == 0x80) k--;
			need = c.txt[i][k] >= 0xF0 ? 4 : c.txt[i][k] >= 0xE0 ? 3 : c.txt[i][k] >= 0xC0 ? 2 : 1;
			if (k + (size_t)need > len) len = k;
		}
	}
	memcpy(buf, c.txt[i], len);
	buf[len] = 0;
	clip_free(&c);
	return (int)len;
}

static inline int clip_get(char *buf, size_t max)
{
	int n = clip_item(0, buf, max);
	return n < 0 ? 0 : n;
}

static inline int clip_hist(int i, char *buf, size_t max) { return clip_item(i, buf, max); }

static inline unsigned clip_seq(void)
{
	clip_t c;
	unsigned s;
	clip_load(&c);
	s = c.seq;
	clip_free(&c);
	return s;
}

static inline int clip_set(const char *text, size_t len)
{
	clip_t c;
	const uint8_t *txt[CLIP_HIST];
	uint32_t ln[CLIP_HIST];
	unsigned n = 0, i;
	int rc;
	if (!text || len == 0) return -1;
	if (len > CLIP_MAX) {                            /* cut on a character boundary */
		len = CLIP_MAX;
		while (len > 0 && ((unsigned char)text[len] & 0xC0) == 0x80) len--;
	}
	clip_load(&c);
	if (c.count && c.len[0] == len && !memcmp(c.txt[0], text, len)) { clip_free(&c); return 0; }   /* the same again */
	txt[n] = (const uint8_t *)text;
	ln[n++] = (uint32_t)len;
	for (i = 0; i < c.count && n < CLIP_HIST; i++) {    /* the old ones follow, the oldest falls off */
		txt[n] = c.txt[i];
		ln[n++] = c.len[i];
	}
	rc = clip_store(c.seq + 1, n, txt, ln);
	clip_free(&c);
	return rc;
}

static inline void clip_clear(void)
{
	clip_t c;
	clip_load(&c);
	clip_store(c.seq + 1, 0, NULL, NULL);
	clip_free(&c);
}
#endif
