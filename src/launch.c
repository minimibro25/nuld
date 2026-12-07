#include "launch.h"
#include "config.h"
#include "saves.h"
#include "games.h"
#include "covers.h"
#include "ra.h"
#include "disc.h"
#include "home.h"

#define EMBER_ELF "mass0:/Ember/ember.elf"


const char *launch_problem(int i) // why X cannot start entry i, or NULL (shown as a toast)
{
	if (cv[i].kind == K_PS2 && !neutrino) return L("Falta Neutrino: cópialo a la carpeta neutrino/", "Neutrino missing: copy it to the neutrino/ folder");
	if (cv[i].kind == K_PS1 && !exists(EMBER_ELF))
		return L("Falta ember.elf en mass0:/Ember/", "ember.elf missing in mass0:/Ember/");
	if (cv[i].kind == K_DISC && (cv[i].disc == D_NONE || cv[i].disc == D_READING)) return L("No hay un disco listo", "No disc ready");
	if (cv[i].kind == K_DISC && (cv[i].disc == D_OTHER || !*cv[i].boot)) return L("Este disco no se puede iniciar", "This disc cannot be started");
	return NULL;
}

const char *launch_err; // why the last launch() came back (toast)

static int vmc_ready(int i) // phase 14: the game's virtual card exists, or is created now (a few seconds, 8 MB)
{
	char path[64], dir[24];
	if (on_catalog(i)) { // phase 17: the card lives on the server, its catalog service makes it
		char name[40], buf[512];
		int body, len;
		vmc_name(i, name, sizeof(name)); // "VMC/<serial>.bin"
		snprintf(path, sizeof(path), "/vmc/%.*s", (int)strlen(name) - 8, name + 4);
		int st = net_ready() < 0 ? -1 : http_req("POST", ini_get(&cfg, "juegos", "servidor", ""), 18290, path, buf, sizeof(buf),
		                                       &body, &len);
		printf("vmc on the server %s: %d\n", path, st);
		return st == 200 || st == 201;
	}
	vmc_file(i, path, sizeof(path));
	if (exists(path)) return 1;
	gfx_begin();
	T->bg(0);
	gfx_alpha(0x80);
	splash_mark(640, 278, 28, TEXT, ACID);
	text_c(&gfx_font_title, 340, cv[i].title, TEXT);
	gfx_tracking(3);
	text_c(&gfx_font_mono, 400, L("CREANDO MEMORY CARD VIRTUAL (8 MB)", "CREATING VIRTUAL MEMORY CARD (8 MB)"), LABEL);
	gfx_tracking(0);
	gfx_end();
	gfx_flip();
	snprintf(dir, sizeof(dir), "%s/VMC", src[(int)cv[i].src].root);
	mkdir(dir, 0777);
	clock_t c0 = clock();
	int ok = vmc_create(path);
	printf("vmc %s: %s in %d ms\n", path, ok ? "created" : "FAILED", (int)((long long)(clock() - c0) * 1000 / CLOCKS_PER_SEC));
	return ok;
}

char self_path[128]; // this ELF as it was started (argv[0]), for restart_self

void restart_self(void) // the setup wizard saved (#15): start NULD again, as launch() leaves for an app
{
	char *argv[2] = {self_path, ""};
	ra_launching = 1, ra_abort = 1;
	for (int t = 0; t < 150 && ra_busy; t++) usleep(10000);
	if (!ra_busy && dl_state != 1 && dl_state != 2) net_down();
	if (disc_tid >= 0) TerminateThread(disc_tid);
	gfx_shutdown();
	run_loader(2, argv);
}

// a server app (catalog APPS/): its ELF over HTTP to <home>/nuld/red.elf, run from there like a USB one. NULL or why not
// ponytail: only the ELF comes down; an app that reads files next to itself needs to be on the USB
static const char *app_fetch(int i, char *file, int n)
{
	for (int t = 0; t < 500 && (dl_state == 1 || dl_state == 2); t++) usleep(20000); // covers stop (ra_launching)
	if (dl_state == 1 || dl_state == 2) return L("Aún se descargan portadas: inténtalo otra vez", "Covers still downloading: try again");
	int body, len, max = cv[i].size + 4096, st = 0;
	char *buf = cv[i].size ? malloc(max) : NULL, path[180];
	if (!buf) return L("Sin memoria para descargar la aplicación", "Not enough memory to download the app");
	snprintf(path, sizeof(path), "/app/%s", cv[i].path + 5);
	st = http_get(ini_get(&cfg, "juegos", "servidor", ""), 18290, path, buf, max, &body, &len);
	snprintf(file, n, "%s/%s/red.elf", homedev, home_dir);
	FILE *f = st == 200 ? fopen(file, "wb") : NULL;
	int ok = f && fwrite(buf + body, len, 1, f) == 1;
	if (f) ok &= fclose(f) == 0;
	free(buf);
	printf("app %s: HTTP %d, %d bytes to %s%s\n", cv[i].path, st, st == 200 ? len : 0, file, ok ? "" : " FAILED");
	if (ok) return NULL;
	static char why[96];
	return snprintf(why, sizeof(why), st == 200 ? L("No se pudo escribir %s", "Could not write %s") : L("El servidor no dio la aplicación (%s)", "The server did not send the app (%s)"),
	                st == 200 ? file : net_err(st)), why;
}

void launch(int i) // per kind (phase 11): Neutrino, Ember, an app ELF, or the BIOS for discs
{
	launch_err = NULL;
	const char *how[4] = {L("INICIANDO CON NEUTRINO", "STARTING WITH NEUTRINO"), L("INICIANDO CON EMBER", "STARTING WITH EMBER"), L("INICIANDO APLICACIÓN", "STARTING APPLICATION"),
	                             L("INICIANDO DISCO", "STARTING DISC")};
	for (int t = 0; t < (theme_id == TH_NULD ? 40 : 64); t++) { // let the confirm sound play while the screen fades to the entry's name
		gfx_begin();
		T->launch(t / 60.f); // the theme's own way out
		gfx_alpha((int)(0x80 * span(t, 0, 20)));
		if (T->flags & TF_MARK) splash_mark(640, 278, 28, TEXT, ACID); // the others put a light of their own there
		text_c(&gfx_font_title, 340, cv[i].title, TEXT);
		gfx_tracking(3);
		text_c(&gfx_font_mono, 400, how[(int)cv[i].kind], LABEL);
		if (ra_game_ok(i) && neutrino_ra && ra_state[i] <= RA_SET) // phase 16: X does not wait for the achievements
			text_c(&gfx_font_mono, 430, ra_state[i] == RA_SET ? L("CON LOGROS", "WITH ACHIEVEMENTS") : L("SIN LOGROS: AÚN NO HABÍA RESPUESTA", "NO ACHIEVEMENTS: NO ANSWER YET"),
			       ra_state[i] == RA_SET ? ACID : LABEL);
		gfx_tracking(0);
		gfx_end();
		gfx_flip();
	}
	if (cv[i].kind == K_PS2 && uses_vmc(i) && !vmc_ready(i)) { launch_err = L("No se pudo crear la memory card virtual", "Could not create the virtual memory card"); return; }
	// no ISO read nor socket call of the achievements worker left half-way under the IOP reset (phase 16: the game
	// hung when launched while its hash was being computed); the render thread sleeps so the worker can stop
	ra_launching = 1, ra_abort = 1;
	for (int t = 0; t < 150 && ra_busy; t++) usleep(10000);
	// phase 16b: the watch list and the agent's config, while the network is still up (the worker takes no new work)
	static char ra_arg[72];
	int ra = 0;
	if (!ra_busy && neutrino_ra && ra_game_ok(i) && ra_state[i] == RA_SET && ra_on)
		ra_abort = 0, ra = ra_prepare(i, ra_arg, sizeof(ra_arg)), ra_abort = 1;
	static char file[200], arg0[200], arg1[200];
	if (cv[i].kind == K_APP && on_catalog(i) && (launch_err = app_fetch(i, file, sizeof(file)))) return;
	if (!ra_busy && dl_state != 1 && dl_state != 2) net_down(); // ponytail: a cover download in flight keeps it up
	// no libcdvd call of the disc thread left half-way under the next program (Neutrino's branch: after its checks)
	if (cv[i].kind != K_PS2 && disc_tid >= 0) TerminateThread(disc_tid);
	if (cv[i].kind == K_DISC) { // the BIOS: PS2LOGO checks and runs the BOOT2 path; PS1DRV takes file name + version
		char *a[2] = {cv[i].boot, "???"}; // ponytail: version "???", as the OSD libraries fall back to
		printf("launch: %s %s\n", cv[i].disc == D_PS2 ? "rom0:PS2LOGO" : "rom0:PS1DRV", cv[i].boot);
		gfx_shutdown();
		SifExitRpc();
		LoadExecPS2(cv[i].disc == D_PS2 ? "rom0:PS2LOGO" : "rom0:PS1DRV", cv[i].disc == D_PS2 ? 1 : 2, a);
		return;
	}
	if (cv[i].kind != K_PS2) { // loader argv: the file, then the program's argv
		if (cv[i].kind == K_PS1) { // Ember receives the .cue path relative to Ember/games/ as argv[1]
			char *argv[3] = {file, arg0, arg1};
			snprintf(file, sizeof(file), "%s", EMBER_ELF);
			snprintf(arg0, sizeof(arg0), "%s", EMBER_ELF);
			snprintf(arg1, sizeof(arg1), "%s", cv[i].path + 12); // after "Ember/games/"
			printf("launch: %s %s\n", file, arg1);
			gfx_shutdown();
			run_loader(3, argv);
			printf("launch failed\n");
			return;
		} else {
			char *argv[2] = {file, arg0};
			if (!on_catalog(i)) snprintf(file, sizeof(file), "%s/%s", homedev, cv[i].path); // else app_fetch's
			snprintf(arg0, sizeof(arg0), "%s", file);
			printf("launch: %s as %s\n", file, arg0);
			gfx_shutdown();
			run_loader(2, argv);
			printf("launch failed\n");
			return;
		}
	}
	static char dvd[200], gsm[24], gc[12] = "-gc=", mc0[64], root[16];
	static char igr[3][48];
	char *argv[16];
	int argc = 0, v = game_video(i), c = game_compat(i), n = 4, st = src[(int)cv[i].src].type;
	// the source as Neutrino names it (phase 14): the BDM driver's name ("usb:" as phase 6, "ata0:", "mx4sio0:",
	// ...; Neutrino takes -bsd from it), the MMCE / UDPFS device as nhddl passes it ("mmce0:/")
	if (st == SRC_USB) strcpy(root, "usb:");
	else snprintf(root, sizeof(root), st == SRC_MMCE ? "%s/" : "%s", src[(int)cv[i].src].root); // "udpfs:" (phase 17)
	argv[argc++] = NEUTRINO; // the file to load
	argv[argc++] = "";       // Neutrino's argv[0]: "" = the same as the file (loader.c), 28 bytes less of arguments
	if (st == SRC_HDL) { // HD Loader partition (Neutrino README: -bsd=ata -bsdfs=hdl -dvd=hdl:<part>)
		argv[argc++] = "-bsd=ata";
		argv[argc++] = "-bsdfs=hdl";
		snprintf(dvd, sizeof(dvd), "-dvd=hdl:%s", cv[i].path);
	} else snprintf(dvd, sizeof(dvd), "-dvd=%s%s", root, cv[i].path);
	if (st == SRC_UDPFS) argv[argc++] = "-bsd=udpfs"; // phase 17: Neutrino loads its own smap / ministack / udpfs
	argv[argc++] = dvd;
	if (uses_vmc(i)) { // virtual memory card in slot 1, on the game's own source (Neutrino -mc0=<file>)
		char name[40];
		vmc_name(i, name, sizeof(name));
		snprintf(mc0, sizeof(mc0), "-mc0=%s%s", root, name);
		argv[argc++] = mc0;
	}
	if (v > 1) { // 480p / 1080i forced by Neutrino's GS mode selector; native: no -gsm
		snprintf(gsm, sizeof(gsm), "-gsm=%s", v == 2 ? "fp2" : "1080ix2");
		if (c) snprintf(gsm + strlen(gsm), sizeof(gsm) - strlen(gsm), ":%d", c);
		argv[argc++] = gsm;
	}
	for (int k = 0; k < 5; k++)
		if (game_gc(i, k)) gc[n++] = gc_modes[k];
	gc[n] = 0;
	if (n > 4) argv[argc++] = gc;
	if (neutrino_igr && igr_exit) // In Game Reset (phase 12): only the NULD fork knows these
		snprintf(igr[0], sizeof(igr[0]), "-igr=0x%04x", igr_exit), argv[argc++] = igr[0];
	if (neutrino_menu && igr_menu) // in-game menu (phase 13)
		snprintf(igr[2], sizeof(igr[2]), "-igrmenu=0x%04x", igr_menu), argv[argc++] = igr[2];
	if (neutrino_igr && (igr_exit || (neutrino_menu && igr_menu)))
		argv[argc++] = "-igrexit=rom0:OSDSYS"; // the reboot: FMCB comes up from the card and autoboots NULD
	if (neutrino_igr && igr_off) snprintf(igr[1], sizeof(igr[1]), "-igroff=0x%04x", igr_off), argv[argc++] = igr[1];
	if (neutrino_lang && neutrino_menu && igr_menu && lang) argv[argc++] = lang == LANG_EN ? "-igrlang=en" : "-igrlang=pt"; // phase 18
	if (ra) argv[argc++] = "-cfg=ra", argv[argc++] = ra_arg; // phase 16b: the achievements agent and its watch list
	if (!strcasecmp(ini_get(&cfg, "juegos", "logo", "no"), "si")) argv[argc++] = "-logo"; // Neutrino runs the game through rom0:PS2LOGO
	// HD Loader needs Neutrino's own load stage (hdlfs; nhddl neutrino.c); so do nuld games, whose network stack is
	// Neutrino's own (the launcher's lwIP is shut down, phase 17)
	if (st != SRC_HDL && st != SRC_UDPFS) argv[argc++] = "-qb";
	int len = 0;
	for (int k = 0; k < argc; k++) len += strlen(argv[k]) + 1;
	if (len > 255) { // the documented limit for Neutrino's arguments (nhddl README "Argument files")
		printf("launch: %d bytes of arguments\n", len);
		launch_err = L("Nombre del ISO demasiado largo para Neutrino: acórtalo", "ISO name too long for Neutrino: shorten it");
		return;
	}
	// any MMCE (MemCard PRO 2, SD2PSX) switches to the game's card, as nhddl mmceMountVMC (#2); a game from the MMCE
	// itself keeps the current card when asked for a shared or the physical one
	if (st != SRC_MMCE || game_mc(i) == MC_GAME) {
		char id[16];
		snprintf(id, sizeof(id), "%.4s_%.3s.%.2s", cv[i].serial, cv[i].serial + 5, cv[i].serial + 8); // SLUS_213.76
		src_mmce_game(id);
	}
	if (disc_tid >= 0) TerminateThread(disc_tid);
	FILE *fp = fopen(LOG_TXT, "a"); // what Neutrino got, for console checks
	printf("launch:");
	if (fp) fprintf(fp, "nuld launch:");
	for (int k = 0; k < argc; k++) {
		printf(" %s", argv[k]);
		if (fp) fprintf(fp, " %s", argv[k]);
	}
	printf("\n");
	if (fp) fprintf(fp, "\n"), fclose(fp);
	gfx_shutdown(); // our vsync handler must not outlive this ELF
	run_loader(argc, argv);
	printf("launch failed\n"); // only reached if the ELF could not be loaded
}
