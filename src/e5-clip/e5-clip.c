/* e5-clip: the clipboard from the shell (see libclip.h)
 *   e5-clip set TEXT...   copy the words           echo hi | e5-clip set    copy stdin (also: e5-clip set -)
 *   e5-clip get           print the clipboard      e5-clip list             the history, newest first
 *   e5-clip pick N        make history item N the current one again
 *   e5-clip seq           the change counter       e5-clip clear
 */
#include "../lvui/libclip.h"

int main(int argc, char **argv)
{
	static char buf[CLIP_MAX + 1];
	const char *cmd = argc > 1 ? argv[1] : "get";
	int i;

	if (!strcmp(cmd, "get")) {
		int n = clip_get(buf, sizeof buf);
		if (n > 0) fwrite(buf, 1, (size_t)n, stdout);
		return n > 0 ? 0 : 1;
	}
	if (!strcmp(cmd, "set")) {
		size_t len = 0;
		if (argc > 2 && strcmp(argv[2], "-")) {
			for (i = 2; i < argc; i++) {
				size_t l = strlen(argv[i]);
				if (len + l + 2 > sizeof buf) break;
				if (i > 2) buf[len++] = ' ';
				memcpy(buf + len, argv[i], l);
				len += l;
			}
		} else {
			size_t n;
			while (len < CLIP_MAX && (n = fread(buf + len, 1, CLIP_MAX - len, stdin)) > 0) len += n;
			while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) len--;      /* echo's newline */
		}
		if (clip_set(buf, len)) { fprintf(stderr, "e5-clip: nothing copied\n"); return 1; }
		return 0;
	}
	if (!strcmp(cmd, "list")) {
		for (i = 0; i < CLIP_HIST; i++) {
			int n = clip_hist(i, buf, 60), k;
			if (n < 0) break;
			for (k = 0; k < n; k++) if (buf[k] == '\n' || buf[k] == '\t') buf[k] = ' ';
			printf("%d: %s\n", i, buf);
		}
		return 0;
	}
	if (!strcmp(cmd, "pick") && argc > 2) {
		int n = clip_hist(atoi(argv[2]), buf, sizeof buf);
		if (n <= 0) return 1;
		/* copy it again (the same text is not stored twice, so the old place is kept and it moves first) */
		{ char old[CLIP_MAX + 1]; int c = clip_get(old, sizeof old); if (c == n && !memcmp(old, buf, (size_t)n)) return 0; }
		return clip_set(buf, (size_t)n) ? 1 : 0;
	}
	if (!strcmp(cmd, "seq")) { printf("%u\n", clip_seq()); return 0; }
	if (!strcmp(cmd, "clear")) { clip_clear(); return 0; }
	fprintf(stderr, "usage: e5-clip get | set [TEXT|-] | list | pick N | seq | clear\n");
	return 2;
}
