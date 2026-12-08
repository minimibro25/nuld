#include "covers.h"
#include "config.h"
#include "games.h"
#include "ra.h"

static void cover_dir(char *buf, size_t max, int is_ps1)
{
	snprintf(buf, max, "%s/%s", homedev, is_ps1 ? "Ember/art" : "covers");
}

static void ps1_folder_name(const char *path, char *out, size_t max)
{
	const char *p = path;
	if (!strncasecmp(p, "Ember/games/", 12)) p += 12;
	const char *slash = strchr(p, '/');
	if (slash && slash > p) {
		size_t len = (size_t)(slash - p);
		if (len >= max) len = max - 1;
		memcpy(out, p, len);
		out[len] = 0;
	} else {
		snprintf(out, max, "%s", p);
		char *dot = strrchr(out, '.');
		if (dot && dot > out) *dot = 0;
	}
}

static const char *cover_key(const entry *e, char *buf, size_t max)
{
	if (e->kind == K_PS1) {
		ps1_folder_name(e->path, buf, max);
		if (*buf) return buf;
	}
	return *e->serial ? e->serial : e->title;
}

static void *make_half(const void *big, int sq) // 128x184 (128x128) grid tile from the big cover, in RAM only (phase 10)
{
	int n = COVER_HW * COVER_TALL(sq, COVER_HW, COVER_HH);
	unsigned short *h = memalign(64, n * 2);
	if (h) cover_half(big, h, sq), SyncDCache(h, h + n);
	return h; // NULL: the grid draws the small cover scaled instead
}

// ---- covers ----
static void *load_c16(const char *path, unsigned w, unsigned h) // header check (cover-art spec); NULL if wrong
{
	FILE *f = fopen(path, "rb");
	unsigned hdr[4];
	void *pix = NULL;
	if (f) setvbuf(f, NULL, _IONBF, 0); // unbuffered: fread goes to the USB in one request, not 1 KB at a time
	if (f && fread(hdr, 16, 1, f) == 1 && !memcmp(hdr, "C16", 4) && hdr[1] == w && hdr[2] == h) {
		pix = memalign(64, w * h * 2);
		if (pix && fread(pix, w * h * 2, 1, f) != 1) { free(pix); pix = NULL; }
	}
	if (f) fclose(f);
	if (pix) SyncDCache(pix, (u8 *)pix + w * h * 2); // gfx_image DMAs it later
	else printf("%s: missing or not a %ux%u .c16, skipped\n", path, w, h);
	return pix;
}

static void cover_files(const char *id, int sq, int is_ps1, void **big, void **small) // <dir>/<id>.c16 + _s.c16, both or none
{
	char path[300], dir[128];
	*big = *small = NULL;
	if (!*id) return;
	cover_dir(dir, sizeof(dir), is_ps1);
	snprintf(path, sizeof(path), "%s/%s.c16", dir, id);
	*big = load_c16(path, LW, COVER_TALL(sq, LW, LH));
	snprintf(path, sizeof(path), "%s/%s_s.c16", dir, id);
	*small = *big ? load_c16(path, SW, COVER_TALL(sq, SW, SH)) : NULL;
	if (!*small) free(*big), *big = NULL;
}

void load_covers(entry *e) // the disc's: the grid's half from the big one
{
	char key[160];
	const char *id = cover_key(e, key, sizeof(key));
	cover_files(id, sq_e(e), e->kind == K_PS1, &e->big, &e->small);
	e->half = e->big ? make_half(e->big, sq_e(e)) : NULL;
}

// ---- covers on demand (#3): the render thread asks for the size it draws, the cover thread reads that file from the
// USB, and at most COVER_KB of them stay in memory; the cover longest off screen goes first. Sizes, as bits: 1 the grid
// tile (half, 46 KB, kept on the USB as <serial>_h.c16), 2 the small one (95 KB), 4 the big one (184 KB).
// cv[0], the disc, keeps its own (disc thread) ----
#define COVER_KB (16 << 10)
volatile char cover_req[MAXC], cover_done[MAXC]; // sizes asked and not read yet / read (or not on the USB)
int cover_seen[MAXC], frame_n; // render thread: the frame each cover was last drawn
int cover_sema = -1, cover_lock = -1;
static int save_c16(const char *id, const char *suffix, const void *px, unsigned w, unsigned h, int is_ps1);

static void *half_file(const char *id, int sq, int is_ps1, void **big, void **small) // _h.c16, made from the big one the first time
{
	char path[300], dir[128];
	cover_dir(dir, sizeof(dir), is_ps1);
	snprintf(path, sizeof(path), "%s/%s_h.c16", dir, id);
	void *h = load_c16(path, COVER_HW, COVER_TALL(sq, COVER_HW, COVER_HH)); // an old-shape one fails here: made again
	if (h) return h;
	cover_files(id, sq, is_ps1, big, small); // read anyway: the caller keeps them too
	if (*big && (h = make_half(*big, sq))) save_c16(id, "_h", h, COVER_HW, COVER_TALL(sq, COVER_HW, COVER_HH), is_ps1);
	return h;
}

static void cover_set(int i, void *im[3], int bits) // cover and download threads; im: half, small, big, taken
{
	void **slot[3] = {&cv[i].half, &cv[i].small, &cv[i].big};
	WaitSema(cover_lock);
	for (int k = 0; k < 3; k++)
		if (im[k] && !*slot[k]) *slot[k] = im[k], im[k] = NULL, bits |= 1 << k;
	cover_done[i] |= bits, cover_req[i] &= ~bits;
	SignalSema(cover_lock);
	for (int k = 0; k < 3; k++) free(im[k]);
}

void cover_evict(void) // render thread, between frames (the GS is done with the last frame's textures)
{
	int kb = 0, old = -1;
	for (int i = 1; i < ncv; i++)
		if ((cv[i].half || cv[i].small || cv[i].big) &&
		    (kb += (cv[i].half ? 46 : 0) + (cv[i].small ? 95 : 0) + (cv[i].big ? 184 : 0), cover_seen[i] < frame_n - 1) &&
		    (old < 0 || cover_seen[i] < cover_seen[old])) old = i;
	if (kb <= COVER_KB || old < 0) return;
	WaitSema(cover_lock);
	void *b = cv[old].big, *s = cv[old].small, *h = cv[old].half;
	cv[old].big = NULL, cv[old].small = NULL, cv[old].half = NULL, cover_req[old] = cover_done[old] = 0;
	SignalSema(cover_lock);
	free(b), free(s), free(h);
}

u8 cover_stack[0x4000] __attribute__((aligned(16)));
void cover_thread(void *arg) // woken by draw_cover
{
	(void)arg;
	for (;;) {
		WaitSema(cover_sema);
		for (int i = 1; i < ncv; i++) {
			int b = cover_req[i];
			if (!b) continue;
			if (cover_seen[i] < frame_n - 2) { cover_req[i] = 0; continue; } // scrolled past: asked again if drawn
			void *im[3] = {NULL, NULL, NULL};
			char path[300], dir[128], key[160];
			const char *id = cover_key(&cv[i], key, sizeof(key));
			int sq = sq_e(&cv[i]);
			int is_ps1 = cv[i].kind == K_PS1;
			cover_dir(dir, sizeof(dir), is_ps1);
			if (b & 1) im[0] = half_file(id, sq, is_ps1, &im[2], &im[1]);
			snprintf(path, sizeof(path), "%s/%s_s.c16", dir, id);
			if (b & 2 && !im[1]) im[1] = load_c16(path, SW, COVER_TALL(sq, SW, SH));
			snprintf(path, sizeof(path), "%s/%s.c16", dir, id);
			if (b & 4 && !im[2]) im[2] = load_c16(path, LW, COVER_TALL(sq, LW, LH));
			cover_set(i, im, b);
		}
	}
}

// ---- cover download (phase 8, option A): missing covers straight from xlenore/ps2-covers over HTTPS, decoded,
// resized and dithered on the EE (cover.c), saved as .c16 pairs; after the splash, in the loader thread ----
#define COVER_HOST "raw.githubusercontent.com"
#define COVER_PATH "/xlenore/%s/main/covers/default/%s.jpg" // ps2-covers as tools/fetch_covers.py; psx-covers (PS1)
static const char *cover_id(int i, char *buf, size_t max) { return cover_key(&cv[i], buf, max); }
static int has_cover(int i) // <dir>/<id>_s.c16 in this entry's shape
{
	char path[300], dir[128], key[160];
	cover_dir(dir, sizeof(dir), cv[i].kind == K_PS1);
	snprintf(path, sizeof(path), "%s/%s_s.c16", dir, cover_id(i, key, sizeof(key))); // written last by save_c16
	FILE *f = fopen(path, "rb");
	unsigned hdr[4] = {0};
	if (f) fread(hdr, 16, 1, f), fclose(f);
	return hdr[2] == (unsigned)COVER_TALL(sq_e(&cv[i]), SW, SH); // not an old PS1 one (184x264, before square covers)
}
static int wants_cover(int i) // a PS2 / PS1 game without covers on the USB
{
	return *cv[i].serial && (cv[i].kind == K_PS2 || cv[i].kind == K_PS1) && !has_cover(i);
}
volatile int dl_state, dl_done, dl_total, dl_got; // state: 0 idle, 1 connecting, 2 downloading, 3 done, NET_ERR_*

static int save_c16(const char *id, const char *suffix, const void *px, unsigned w, unsigned h, int is_ps1)
{
	char path[300], dir[128];
	unsigned hdr[4] = {0, w, h, 0};
	memcpy(hdr, "C16", 4);
	cover_dir(dir, sizeof(dir), is_ps1);
	snprintf(path, sizeof(path), "%s/%s%s.c16", dir, id, suffix);
	FILE *f = fopen(path, "wb");
	if (f) setvbuf(f, NULL, _IONBF, 0); // as load_c16
	int ok = f && fwrite(hdr, 16, 1, f) == 1 && fwrite(px, w * h * 2, 1, f) == 1;
	if (f) ok &= fclose(f) == 0;
	if (!ok) remove(path); // load_c16 would skip a short file anyway; keep the USB clean
	return ok;
}

static int cover_store(int i, const unsigned char *img, int n) // a JPG / PNG -> the .c16 pair on the USB and on screen
{
	char key[160];
	int is_ps1 = cv[i].kind == K_PS1;
	const char *id = cover_id(i, key, sizeof(key));
	int sq = sq_e(&cv[i]), lh = COVER_TALL(sq, LW, LH), sh = COVER_TALL(sq, SW, SH);
	unsigned short *big = memalign(64, LW * lh * 2), *small = memalign(64, SW * sh * 2);
	if (!big || !small || !cover_from_image(img, n, big, small, sq)) { free(big), free(small); return 0; }
	save_c16(id, "", big, LW, lh, is_ps1); // shown even if the USB write fails; made again next boot
	save_c16(id, "_s", small, SW, sh, is_ps1);
	SyncDCache(big, big + LW * lh);
	SyncDCache(small, small + SW * sh);
	cover_set(i, (void *[3]){NULL, small, big}, 0); // off screen, cover_evict drops it again
	return 1;
}

// OPL's art (README "ART"): ART/<SLUS_209.46>_COV.jpg|png for games, ART/<ELF file>_COV.png for apps, in the root of
// the launcher's device or of the game's source, or for the server's games its catalog's GET /art/ (#19: the art
// lives next to the games); turned into the .c16 pair once, before any download. Loader thread: the network's owner
void art_import(void)
{
	char path[360], name[160];
	int got = 0, max = 1 << 20;
	char *net = NULL; // the server's answers
	snprintf(path, sizeof(path), "%s/covers", homedev);
	mkdir(path, 0777);
	snprintf(path, sizeof(path), "%s/Ember", homedev);
	mkdir(path, 0777);
	snprintf(path, sizeof(path), "%s/Ember/art", homedev);
	mkdir(path, 0777);
	for (int i = 1; i < ncv; i++) {
		if (has_cover(i)) continue;
		if (cv[i].kind == K_PS1) {
			ps1_folder_name(cv[i].path, name, sizeof(name));
			if (!*name) continue;
		} else if (*cv[i].serial) // dash form back to OPL's: SLUS-20946 -> SLUS_209.46
			snprintf(name, sizeof(name), "%.4s_%.3s.%.2s", cv[i].serial, cv[i].serial + 5, cv[i].serial + 8);
		else if (cv[i].kind == K_APP) // ponytail: a server app's URL-quoted name only matches without spaces
			snprintf(name, sizeof(name), "%s", strrchr(cv[i].path, '/') + 1);
		else continue;
		const char *roots[2] = {homedev, src[(int)cv[i].src].root};
		FILE *f = NULL;
		for (int r = 0; r < 2 && !f; r++)
			for (int e = 0; e < 2 && !f; e++) {
				if (r && (!strcmp(roots[1], homedev) || src[(int)cv[i].src].type == SRC_HDL || on_catalog(i))) break; // not mounted
				if (cv[i].kind == K_PS1)
					snprintf(path, sizeof(path), "%s/Ember/art/%s.%s", roots[r], name, e ? "jpg" : "png");
				else
					snprintf(path, sizeof(path), "%s/ART/%s_COV.%s", roots[r], name, e ? "jpg" : "png");
				f = fopen(path, "rb");
			}
		if (!f && on_catalog(i) && (net || (net = malloc(max)))) { // the server's ART/ (name URL-quoted for apps)
			int st = 0, body, len;
			for (int e = 0; e < 2 && st != 200; e++) {
				snprintf(path, sizeof(path), "/art/%s_COV.%s", name, e ? "jpg" : "png");
				st = http_get(ini_get(&cfg, "juegos", "servidor", ""), 18290, path, net, max, &body, &len);
			}
			if (st == 200) {
				int ok = cover_store(i, (unsigned char *)net + body, len);
				got += ok;
				if (!ok) printf("server %s: not a cover OPL art could make\n", path);
			}
			continue;
		}
		if (!f) continue;
		fseek(f, 0, SEEK_END);
		long n = ftell(f);
		unsigned char *buf = n > 0 && n < (4 << 20) ? malloc(n) : NULL;
		fseek(f, 0, SEEK_SET);
		int ok = buf && fread(buf, n, 1, f) == 1 && cover_store(i, buf, n);
		fclose(f), free(buf);
		got += ok;
		if (!ok) printf("%s: not a cover OPL art could make\n", path);
	}
	free(net);
	printf("art: %d covers from OPL's ART/\n", got);
}

void download_covers(void)
{
	if (strcasecmp(ini_get(&cfg, "portadas", "descargar", "si"), "si")) return;
	for (int i = 1; i < ncv; i++) dl_total += wants_cover(i); // not the disc entry: its covers come from the USB
	if (!dl_total) return;
	dl_state = 1;
	int r = net_ready();
	if (r < 0) { dl_state = r; return; }
	dl_state = 2;
	int max = 1 << 20; // a JPG + headers; xlenore covers are about 135 KB (SLUS-21376)
	char *buf = malloc(max);
	char dir[32];
	snprintf(dir, sizeof(dir), "%s/covers", homedev);
	mkdir(dir, 0777);
	snprintf(dir, sizeof(dir), "%s/Ember", homedev);
	mkdir(dir, 0777);
	snprintf(dir, sizeof(dir), "%s/Ember/art", homedev);
	mkdir(dir, 0777);
	clock_t c0 = clock();
	for (int i = 0; buf && i < ncv && dl_state == 2 && !ra_launching; i++) { // a server app's launch needs the network
		if (i == 0 || !wants_cover(i)) continue;
		char path[96];
		int body, len;
		snprintf(path, sizeof(path), COVER_PATH, cv[i].kind == K_PS1 ? "psx-covers" : "ps2-covers", cv[i].serial);
		int st = https_get(COVER_HOST, path, buf, max, &body, &len);
		if (st == NET_ERR_CONNECT && !dl_done) // the first connection right after the lease failed once on the console
			sleep(2), st = https_get(COVER_HOST, path, buf, max, &body, &len);
		if (st < 0) { dl_state = st; break; } // network or TLS: the rest would fail the same way
		if (st == 200 && cover_store(i, (unsigned char *)buf + body, len)) dl_got++; // 404: the generic one stays
		dl_done++;
	}
	free(buf);
	int ms = (int)((clock() - c0) * 1000 / CLOCKS_PER_SEC);
	printf("covers: %d of %d downloaded in %d ms, state %d\n", dl_got, dl_total, ms, dl_state);
	FILE *fp = fopen(LOG_TXT, "a"); // gate: time per pair
	if (fp) fprintf(fp, "nuld covers: %d of %d downloaded in %d ms (%d ms per pair), state %d %s (me %s)\n", dl_got, dl_total,
	                ms, dl_got ? ms / dl_got : 0, dl_state, net_why, net_ip()), fclose(fp);
	if (dl_state == 2) dl_state = 3;
}
