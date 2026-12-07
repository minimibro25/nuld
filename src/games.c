#include "games.h"
#include "config.h"

int fx_read(void *ctx, unsigned lba, void *buf, unsigned n) // 64-bit seek: ISOs are up to 8 GB
{
	int fd = *(int *)ctx;
	return fileXioLseek64(fd, (s64)lba * 2048, FIO_SEEK_SET) >= 0 && fileXioRead(fd, buf, n) == (int)n;
}

// Raw 2352-byte BIN sector reader for PS1 (Mode 2 data 24 bytes in, Mode 1 data 16 bytes in)
static int bin_read(void *ctx, unsigned lba, void *buf, unsigned n)
{
	int fd = *(int *)ctx;
	for (unsigned k = 0; k * 2048 < n; k++) {
		unsigned part = n - k * 2048 < 2048 ? n - k * 2048 : 2048;
		if (fileXioLseek64(fd, (s64)(lba + k) * 2352 + 24, FIO_SEEK_SET) < 0 ||
		    fileXioRead(fd, (u8 *)buf + k * 2048, part) != (int)part) return 0;
	}
	return 1;
}

static int has_ext(const char *name, const char *ext)
{
	int n = strlen(name), e = strlen(ext);
	return n > e && !strcasecmp(name + n - e, ext);
}

int udpfs_cat; // [juegos] servidor set: udpfs games come from its catalog (phase 17), else udpfs is mounted (#10)
int on_catalog(int i) { return src[(int)cv[i].src].type == SRC_UDPFS && udpfs_cat; }

static int count_dir(const char *root, const char *dir, const char *ext)
{
	char path[64];
	struct dirent *e;
	int n = 0;
	snprintf(path, sizeof(path), "%s/%s", root, dir);
	DIR *d = opendir(path);
	while (d && (e = readdir(d))) n += ext ? has_ext(e->d_name, ext) : e->d_name[0] != '.';
	if (d) closedir(d);
	return n;
}

static int count_ember(const char *root)
{
	char path[300], sub[300];
	struct dirent *e, *se;
	int n = 0;
	snprintf(path, sizeof(path), "%s/Ember/games", root);
	DIR *d = opendir(path);
	while (d && (e = readdir(d))) {
		if (e->d_name[0] == '.') continue;
		if (has_ext(e->d_name, ".cue")) { n++; continue; }
		snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
		DIR *sd = opendir(sub);
		while (sd && (se = readdir(sd)))
			if (has_ext(se->d_name, ".cue")) n++;
		if (sd) closedir(sd);
	}
	if (d) closedir(d);
	return n;
}

// Parse the first FILE "..." line inside a .cue to locate its .bin and extract the PS1 serial for covers
static int cue_serial(const char *cue_path, char *raw)
{
	FILE *f = fopen(cue_path, "r");
	if (!f) return 0;
	char line[256], bin_name[200] = {0};
	while (fgets(line, sizeof(line), f)) {
		char *q1 = strchr(line, '"');
		if (q1 && strstr(line, "FILE")) {
			char *q2 = strchr(q1 + 1, '"');
			if (q2 && q2 > q1 + 1) {
				int len = q2 - (q1 + 1);
				if (len >= (int)sizeof(bin_name)) len = sizeof(bin_name) - 1;
				memcpy(bin_name, q1 + 1, len);
				bin_name[len] = 0;
				break;
			}
		}
	}
	fclose(f);
	if (!*bin_name) return 0;
	char bin_path[300];
	const char *slash = strrchr(cue_path, '/');
	if (slash) snprintf(bin_path, sizeof(bin_path), "%.*s/%s", (int)(slash - cue_path), cue_path, bin_name);
	else snprintf(bin_path, sizeof(bin_path), "%s", bin_name);
	int fd = fileXioOpen(bin_path, FIO_O_RDONLY);
	int ok = fd >= 0 && iso_serial(bin_read, &fd, 1, raw);
	if (fd >= 0) fileXioClose(fd);
	return ok;
}

static void add_ember_cue(int s, int *n, const char *rel_path, const char *cue_name)
{
	if (*n >= MAXC) return;
	char path[300], raw[16];
	snprintf(cv[*n].path, sizeof(cv[*n].path), "Ember/games/%s", rel_path);
	snprintf(path, sizeof(path), "%s/%s", src[s].root, cv[*n].path);
	int ok = cue_serial(path, raw);
	if (!ok) ok = name_serial(cue_name, raw);
	done_n++;
	memset(cv[*n].serial, 0, sizeof(cv[*n].serial));
	if (ok) serial_dash(raw, cv[*n].serial);
	iso_title(cue_name, cv[*n].title, sizeof(cv[*n].title));
	cv[*n].kind = K_PS1, cv[*n].cd = 0, cv[*n].src = s;
	(*n)++;
}

static int scan_ember(int s, int n) // Scans Ember/games/*.cue and Ember/games/<subfolder>/*.cue
{
	struct dirent *e, *se;
	char base[300], sub[300], rel[240];
	snprintf(base, sizeof(base), "%s/Ember/games", src[s].root);
	DIR *d = opendir(base);
	while (d && (e = readdir(d)) && n < MAXC) {
		if (e->d_name[0] == '.') continue;
		if (has_ext(e->d_name, ".cue")) {
			add_ember_cue(s, &n, e->d_name, e->d_name);
			continue;
		}
		snprintf(sub, sizeof(sub), "%s/%s", base, e->d_name);
		DIR *sd = opendir(sub);
		while (sd && (se = readdir(sd)) && n < MAXC) {
			if (!has_ext(se->d_name, ".cue")) continue;
			snprintf(rel, sizeof(rel), "%s/%s", e->d_name, se->d_name);
			add_ember_cue(s, &n, rel, se->d_name);
		}
		if (sd) closedir(sd);
	}
	if (d) closedir(d);
	return n;
}

unsigned src_want; // config [juegos] origen (phase 14)

static int scan_dir(int s, int k, int n) // ISOs (k 0 DVD, 1 CD) of source s from cv[n]
{
	static const char *dirs[2] = {"DVD", "CD"};
	struct dirent *e;
	char path[300], raw[16];
	snprintf(path, sizeof(path), "%s/%s", src[s].root, dirs[k]);
	DIR *d = opendir(path);
	while (d && (e = readdir(d)) && n < MAXC) {
		if (!has_ext(e->d_name, ".iso")) continue;
		snprintf(cv[n].path, sizeof(cv[n].path), "%s/%s", dirs[k], e->d_name);
		snprintf(path, sizeof(path), "%s/%s", src[s].root, cv[n].path);
		int fd = fileXioOpen(path, FIO_O_RDONLY);
		int ok = fd >= 0 && iso_serial(fx_read, &fd, 0, raw); // SYSTEM.CNF; the OPL name after
		if (fd >= 0) fileXioClose(fd);
		if (!ok) ok = name_serial(e->d_name, raw);
		done_n++;
		if (!ok) { printf("%s: no PS2 SYSTEM.CNF nor OPL serial in the name, skipped\n", path); continue; }
		memset(cv[n].serial, 0, sizeof(cv[n].serial));
		if (ok) serial_dash(raw, cv[n].serial);
		iso_title(e->d_name, cv[n].title, sizeof(cv[n].title));
		cv[n].kind = K_PS2, cv[n].cd = k == 1, cv[n].src = s;
		n++;
	}
	if (d) closedir(d);
	return n;
}

// phase 17: the games of the server's catalog (tools/nuld_catalog.py on [juegos] servidor, HTTP 18290), read with
// the launcher's own network: udpfs is not mounted, so covers and achievements keep working for them
const char *net_err(int r) // a NET_ERR_* or an HTTP status, in words (#4: the SELECT overlay)
{
	static char http[16];
	switch (r) {
	case NET_ERR_MODULES: return L("drivers de red", "network drivers");
	case NET_ERR_LINK: return L("cable no detectado", "cable not detected");
	case NET_ERR_DHCP: return L("sin respuesta DHCP", "no DHCP answer");
	case NET_ERR_DNS: return "DNS";
	case NET_ERR_CONNECT: return L("no conecta", "connection failed");
	case NET_ERR_TLS: return "TLS";
	case NET_ERR_PROTO: return L("respuesta inválida", "bad response");
	case NET_ERR_BUSY: return L("el adaptador es de UDPBD", "the adapter belongs to UDPBD");
	}
	return snprintf(http, sizeof(http), "HTTP %d", r), http;
}
int net_res = 1; // net_ready's result, for the log; 1: not tried (declared above vmc_remote)
int net_ready(void) // loader thread: the network up once, for the covers and the achievements; 0 or NET_ERR_*
{
	int r = net_res;
	if (r == 1) net_res = r = net_up(ini_get(&cfg, "red", "ip", "dhcp"), ini_get(&cfg, "red", "mascara", "255.255.255.0"),
	                       ini_get(&cfg, "red", "puerta", ""), ini_get(&cfg, "red", "dns", ""));
	return r;
}
static int catalog_load(int s, int n)
{
	const char *host = ini_get(&cfg, "juegos", "servidor", ""), *why = NULL;
	static char detail[192];
	int body, len, max = 256 << 10, got = 0, r = 0;
	char *buf = malloc(max);
	if (!buf || (r = net_ready()) < 0)
		snprintf(detail, sizeof(detail), L("Sin red (%s): no se leyó el catálogo de juegos del servidor", "No network (%s): the server's game catalog was not read"), net_err(r)), why = detail;
	else if ((r = http_get(host, 18290, "/catalog", buf, max - 1, &body, &len)) != 200)
		snprintf(detail, sizeof(detail), L("El catálogo de %s:18290 no respondió (%s): ¿corre nuld_catalog.py? (sin él: servidor vacío)", "The catalog at %s:18290 did not answer (%s): nuld_catalog.py running? (none: empty servidor)"),
		         host, net_err(r)), why = detail;
	else {
		char *p = buf + body;
		cat_ent e;
		src_udpfs_ip(NDIR, net_ip()); // the game's ministack: our address now (fixed or the lease)
		buf[body + len] = 0;
		while (n < MAXC && catalog_next(&p, &e)) {
			int app = !strncmp(e.path, "APPS/", 5); // the server's apps: path URL-quoted, size for the download
			if (!app && (!strcmp(e.serial, "-") || strlen(e.serial) != 11)) continue; // as scan_dir: no serial, not listed
			entry *c = &cv[n++];
			memset(c, 0, sizeof(*c));
			snprintf(c->path, sizeof(c->path), "%s", e.path);
			snprintf(c->title, sizeof(c->title), "%s", e.title);
			if (!app) serial_dash(e.serial, c->serial);
			if (strlen(e.hash) == 32) snprintf(c->hash, sizeof(c->hash), "%s", e.hash);
			c->kind = app ? K_APP : K_PS2, c->cd = !strncmp(e.path, "CD/", 3), c->src = s, c->size = e.size;
			done_n++, total_n++, got++; // the server's games are known only now: the splash's total grows with them
		}
	}
	free(buf);
	printf("catalog %s: %d games%s%s\n", host, got, why ? ", " : "", why ? why : "");
	if (why && !src_why) src_why = why;
	if (why) src_err[SRC_UDPFS] = why;
	return n;
}

typedef struct { int s, n; } hdl_ctx;
static void hdl_add(void *p, const char *part, const char *title, const char *startup) // one HD Loader game
{
	hdl_ctx *c = p;
	if (c->n >= MAXC || strlen(startup) != 11) return; // "SLUS_213.76"
	entry *e = &cv[c->n++];
	snprintf(e->path, sizeof(e->path), "%s", part);
	snprintf(e->title, sizeof(e->title), "%s", *title ? title : part);
	serial_dash(startup, e->serial);
	e->kind = K_PS2, e->src = c->s;
	done_n++, total_n++; // as the catalog: not counted beforehand
}

static int by_title(const void *a, const void *b) // then by source
{
	const entry *x = a, *y = b;
	int c = strcasecmp(x->title, y->title);
	return c ? c : x->src - y->src;
}

void load_games(void) // PS2 ISOs of every source, PS1 CUEs (Ember) and apps of the USB: serial, title, covers
{
	static ini cfg_app; // APPS/<dir>/title.cfg: "title=" and "boot=" (OPL)
	struct dirent *e;
	char path[300];
	int n = 1; // cv[0]: the disc drive, filled in by the disc thread
	cv[0].kind = K_DISC, cv[0].disc = D_NONE;
	snprintf(cv[0].title, sizeof(cv[0].title), L("Sin disco", "No disc"));
	total_n = (src[0].type == SRC_USB ? count_ember(homedev) : 0) + count_dir(homedev, "APPS", NULL);
	for (int s = 0; s < nsrc; s++)
		if (src[s].type != SRC_HDL && !(src[s].type == SRC_UDPFS && udpfs_cat) && (s || src_want & 1u << src[0].type))
			total_n += count_dir(src[s].root, "DVD", ".iso") + count_dir(src[s].root, "CD", ".iso");
	for (int s = 0; s < nsrc; s++) {
		if (src[s].type == SRC_HDL) {
			hdl_ctx c = {s, n};
			src_hdl_scan(hdl_add, &c);
			n = c.n;
		} else if (src[s].type == SRC_UDPFS && udpfs_cat)
			n = catalog_load(s, n);
		else if (s || src_want & 1u << src[0].type) // src[0] is the home: its PS2 games only if it is a source
			n = scan_dir(s, 1, scan_dir(s, 0, n));
	}
	if (src[0].type == SRC_USB) n = scan_ember(0, n); // PS1: Ember reads mass0:/Ember/games/
	snprintf(path, sizeof(path), "%s/APPS", homedev);
	DIR *d = opendir(path);
	while (d && (e = readdir(d)) && n < MAXC) {
		if (e->d_name[0] == '.') continue;
		done_n++;
		if (has_ext(e->d_name, ".elf")) { // a loose ELF: titled by its name
			snprintf(cv[n].path, sizeof(cv[n].path), "APPS/%s", e->d_name);
			iso_title(e->d_name, cv[n].title, sizeof(cv[n].title));
		} else { // a folder with title.cfg
			snprintf(path, sizeof(path), "%s/APPS/%s/title.cfg", homedev, e->d_name);
			if (!ini_load(&cfg_app, path) || !*ini_get(&cfg_app, "", "boot", "")) continue;
			snprintf(cv[n].path, sizeof(cv[n].path), "APPS/%s/%s", e->d_name, ini_get(&cfg_app, "", "boot", ""));
			snprintf(cv[n].title, sizeof(cv[n].title), "%s", ini_get(&cfg_app, "", "title", e->d_name));
		}
		cv[n].kind = K_APP, cv[n].src = 0;
		n++;
	}
	if (d) closedir(d);
	qsort(cv + 1, n - 1, sizeof(entry), by_title); // readdir order is the FAT order; the disc stays first
	ncv = n;
}

// SELECT overlay (#4): every wanted source, up with its entries or why not, then the network
int status_text(char *b, int max)
{
	int k = 0;
	for (int t = 0; t < SRC_N && k < max; t++) {
		if (t == SRC_HDL || !(src_want & 1u << t)) continue; // hdl is the HDD row (src_mask sets both)
		int up = 0, games = 0;
		for (int j = 0; j < nsrc; j++)
			if (src[j].type == t || (t == SRC_HDD && src[j].type == SRC_HDL)) {
				up = 1;
				for (int i = 0; i < ncv; i++) games += cv[i].src == j && cv[i].kind != K_DISC;
			}
		if (src_err[t]) k += snprintf(b + k, max - k, "%-7s %s\n", src_label[t], src_err[t]);
		else if (up) k += snprintf(b + k, max - k, L("%-7s OK, %d juegos\n", "%-7s OK, %d games\n"), src_label[t], games);
		else k += snprintf(b + k, max - k, L("%-7s no encontrado\n", "%-7s not found\n"), src_label[t]);
	}
	const char *ip = ini_get(&cfg, "red", "ip", "dhcp");
	if (k >= max) return max - 1;
	if (net_busy) k += snprintf(b + k, max - k, L("RED     de Neutrino (UDPBD / UDPFS), IP %s\n", "NETWORK Neutrino's (UDPBD / UDPFS), IP %s\n"), ip);
	else if (net_res == 1) k += snprintf(b + k, max - k, L("RED     sin usar\n", "NETWORK not used\n"));
	else if (net_res < 0) k += snprintf(b + k, max - k, L("RED     %s\n", "NETWORK %s\n"), net_err(net_res));
	else k += snprintf(b + k, max - k, L("RED     %s (%s)\n", "NETWORK %s (%s)\n"), net_ip(), strcasecmp(ip, "dhcp") ? L("fija", "fixed") : "DHCP");
	return k < max ? k : max - 1;
}
