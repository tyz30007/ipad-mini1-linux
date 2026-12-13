/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * p105-taskmgr -- lightweight freeze/resume & memory-pressure watchdog
 * for iPad mini 1 (P105AP, 477 MiB RAM, labwc + waybar + LZ4 zram0).
 *
 * Inspired by avillagran/omarchy-task-manager, stripped to pure POSIX/Linux C
 * with no external library dependencies.
 *
 * Features:
 *   - Tracks the focused Wayland window via raw zwlr_foreign_toplevel_manager_v1
 *     (no libwayland dependency) so the active app is never auto-frozen, and
 *     tapping a paused app in Waybar's taskbar automatically resumes it.
 *   - Freezes/resumes whole app process families via pidfd_open +
 *     pidfd_send_signal (checked against /proc/<pid>/stat starttime to prevent
 *     PID-reuse races). Frozen apps drop to 0% CPU and let the kernel's
 *     vm.swappiness=80 compress their idle pages into LZ4 zram0.
 *   - Automatic actions (watchdog, pause-bg, freeze on minimize/blank) only
 *     touch apps of the labwc session: labwc descendants, or processes whose
 *     environment carries WAYLAND_DISPLAY, that started after labwc and are
 *     not under getty/login/dropbear/sshd, a rescue shell or a p105-* /
 *     omarchy-* helper (labwc and p105-menu start apps via setsid, so they
 *     are reparented to PID 1).
 *   - Auto-freezes the largest unfocused session app under sustained memory
 *     pressure, auto-resumes one family at a time after 10 s of healthy RAM
 *     (only the processes it froze for pressure, never manual pauses), and
 *     last-resort kills only if both RAM and swap are nearly exhausted.
 *   - Event-driven Waybar JSON output via SIGRTMIN+9 (zero idle polling).
 *   - One daemon at a time: the daemon holds a non-blocking flock on its pid
 *     file and a second one exits before touching anything.
 *
 * Usage:
 *   p105-taskmgr daemon              run background watchdog + focus tracker
 *   p105-taskmgr status              print Waybar JSON line
 *   p105-taskmgr list                print user apps (tab-separated)
 *   p105-taskmgr pause <pid>         manually freeze app family
 *   p105-taskmgr resume <pid>        thaw app family
 *   p105-taskmgr pause-bg            freeze all unfocused user apps
 *   p105-taskmgr resume-all          thaw every paused app
 *   p105-taskmgr kill <pid>          thaw + SIGTERM, escalate to SIGKILL
 *   p105-taskmgr watchdog [on|off]   query or toggle auto-freeze watchdog
 *   p105-taskmgr freeze-idle [on|off] query or toggle auto-freeze on minimize/screen-blank
 */
#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_pidfd_send_signal
#define SYS_pidfd_send_signal 424
#endif
#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif

/*
 * PROC_ROOT, RUN_DIR and BL_POWER_PATH can be overridden at compile time so
 * the host tests can drive the real policy code on a fake /proc tree. A build
 * with -DP105_TASKMGR_TEST also routes every signal to taskmgr_test_signal()
 * (supplied by the test driver), so a fake tree can never make the code signal
 * a real process. Production builds use the defaults below.
 */
#ifndef PROC_ROOT
#define PROC_ROOT         "/proc"
#endif
#ifndef RUN_DIR
#define RUN_DIR           "/run/p105-taskmgr"
#endif
#define STATE_FILE        RUN_DIR "/state.json"
#define PAUSED_FILE       RUN_DIR "/paused"
#define PAUSED_LOCK_FILE  RUN_DIR "/paused.lock"
#define FOCUSED_FILE      RUN_DIR "/focused"
#define WATCHDOG_OFF_FILE RUN_DIR "/watchdog-off"
#define FREEZE_IDLE_FILE  RUN_DIR "/freeze-idle"
#define PID_FILE          RUN_DIR "/daemon.pid"
#ifndef BL_POWER_PATH
#define BL_POWER_PATH     "/sys/class/backlight/apple-pmu-wled/bl_power"
#endif

#ifdef P105_TASKMGR_TEST
int taskmgr_test_signal(pid_t pid, int sig);
#endif

#define WAYBAR_SIGNAL     (SIGRTMIN + 9)
#define TICK_MS           2000
#define CRIT_TICKS_NEEDED 2     /* 4 s sustained critical before auto-freeze */
#define RESUME_TICKS_OK   5     /* 10 s sustained healthy before auto-resume */
#define MINIMIZE_GRACE_MS 3000  /* wait 3 s after minimize before auto-freeze */
#define MIN_FREEZE_RSS_KB (12 * 1024) /* 12 MiB floor for auto-freeze */
#define MAX_PROCS         512
#define MAX_PAUSED        128
#define MAX_TOPLEVELS     64

/* Wayland fixed object IDs */
#define WL_DISPLAY_ID     1u
#define WL_REGISTRY_ID    2u
#define WL_SYNC_ID        3u
#define WL_FTM_ID         4u    /* zwlr_foreign_toplevel_manager_v1 */

enum pressure_level {
	LVL_CALM = 0,
	LVL_ELEVATED = 1,
	LVL_CRITICAL = 2,
	LVL_EMERGENCY = 3,
};

struct mem_info {
	long total_kb;
	long avail_kb;
	long swap_total_kb;
	long swap_free_kb;
};

struct proc_info {
	pid_t pid;
	pid_t ppid;
	char state;
	unsigned long long starttime;
	long rss_kb;
	char comm[32];
	char cmdline[160];
	int is_protected;
	int is_focused;
	int is_paused;
	int is_auto_paused;
	int is_session_app;
};

enum freeze_reason {
	FREEZE_MANUAL = 0,
	FREEZE_PRESSURE = 1,
	FREEZE_MINIMIZED = 2,
	FREEZE_BLANKED = 3,
};

struct paused_entry {
	pid_t pid;
	unsigned long long starttime;
	int auto_frozen; /* enum freeze_reason */
	char comm[32];
};

struct toplevel {
	uint32_t id;
	int in_use;
	char app_id[128];
	char title[128];
	int activated;
	int minimized;
	int64_t minimized_since;
	char pend_app_id[128];
	char pend_title[128];
	int pend_activated;
	int pend_minimized;
};

static volatile sig_atomic_t g_quit = 0;

static void on_signal(int sig)
{
	(void)sig;
	g_quit = 1;
}

static int64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static long page_size_kb(void)
{
	static long kb = 0;

	if (!kb) {
		long ps = sysconf(_SC_PAGESIZE);
		kb = (ps > 0) ? (ps / 1024) : 4;
		if (kb <= 0)
			kb = 4;
	}
	return kb;
}

static void ensure_run_dir(void)
{
	mkdir(RUN_DIR, 0755);
}

static int write_atomic(const char *path, const char *data, size_t len)
{
	char tmp[256];
	int fd;

	ensure_run_dir();
	snprintf(tmp, sizeof(tmp), "%s.tmp.%ld", path, (long)getpid());
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return -1;
	while (len > 0) {
		ssize_t n = write(fd, data, len);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			unlink(tmp);
			return -1;
		}
		data += n;
		len -= (size_t)n;
	}
	close(fd);
	if (rename(tmp, path) < 0) {
		unlink(tmp);
		return -1;
	}
	return 0;
}

/* ---- /proc helpers & pidfd signalling ------------------------------------ */

static int read_mem_info(struct mem_info *m)
{
	FILE *f = fopen(PROC_ROOT "/meminfo", "r");
	char line[128];

	memset(m, 0, sizeof(*m));
	if (!f)
		return -1;
	while (fgets(line, sizeof(line), f)) {
		long v = 0;
		if (sscanf(line, "MemTotal: %ld kB", &v) == 1)
			m->total_kb = v;
		else if (sscanf(line, "MemAvailable: %ld kB", &v) == 1)
			m->avail_kb = v;
		else if (sscanf(line, "SwapTotal: %ld kB", &v) == 1)
			m->swap_total_kb = v;
		else if (sscanf(line, "SwapFree: %ld kB", &v) == 1)
			m->swap_free_kb = v;
	}
	fclose(f);
	return (m->total_kb > 0) ? 0 : -1;
}

static int read_proc_stat(pid_t pid, pid_t *ppid, char *state,
			  unsigned long long *starttime, long *rss_kb,
			  char *comm, size_t comm_sz)
{
	char path[256], buf[1024];
	int fd;
	ssize_t n;
	char *lp, *rp, *p;
	int field = 3;
	long rss_pages = 0;

	snprintf(path, sizeof(path), PROC_ROOT "/%d/stat", (int)pid);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';

	lp = strchr(buf, '(');
	rp = strrchr(buf, ')');
	if (!lp || !rp || rp <= lp)
		return -1;

	if (comm && comm_sz > 0) {
		size_t clen = (size_t)(rp - lp - 1);
		if (clen >= comm_sz)
			clen = comm_sz - 1;
		memcpy(comm, lp + 1, clen);
		comm[clen] = '\0';
	}

	p = rp + 2;
	if (!*p)
		return -1;
	if (state)
		*state = *p;

	/* Advance past state (field 3) */
	while (*p && *p != ' ')
		p++;
	while (*p == ' ')
		p++;
	field = 4;

	if (ppid)
		*ppid = 0;
	if (starttime)
		*starttime = 0;

	while (*p && field <= 24) {
		char *end = NULL;
		if (field == 4 && ppid) {
			*ppid = (pid_t)strtol(p, &end, 10);
		} else if (field == 22 && starttime) {
			*starttime = strtoull(p, &end, 10);
		} else if (field == 24) {
			rss_pages = strtol(p, &end, 10);
		} else {
			end = p;
			while (*end && *end != ' ')
				end++;
		}
		p = end;
		while (*p == ' ')
			p++;
		field++;
	}

	if (rss_kb)
		*rss_kb = (rss_pages > 0) ? (rss_pages * page_size_kb()) : 0;
	return 0;
}

static void read_proc_cmdline(pid_t pid, char *out, size_t sz)
{
	char path[256];
	int fd;
	ssize_t n;

	if (sz == 0)
		return;
	out[0] = '\0';
	snprintf(path, sizeof(path), PROC_ROOT "/%d/cmdline", (int)pid);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	n = read(fd, out, sz - 1);
	close(fd);
	if (n <= 0)
		return;
	for (ssize_t i = 0; i < n; i++) {
		if (out[i] == '\0')
			out[i] = ' ';
	}
	while (n > 0 && out[n - 1] == ' ')
		n--;
	out[n] = '\0';
}

/*
 * 1 if /proc/<pid>/environ has a non-empty WAYLAND_DISPLAY= entry. Any read
 * failure (gone, not ours, no permission) counts as "no": a process we cannot
 * inspect is never treated as a session app.
 */
static int proc_has_wayland_env(pid_t pid)
{
	static const char key[] = "WAYLAND_DISPLAY=";
	const size_t klen = sizeof(key) - 1;
	char path[256], buf[1024];
	size_t mpos = 0, total = 0;
	int fd, matching = 1, found = 0;

	snprintf(path, sizeof(path), PROC_ROOT "/%d/environ", (int)pid);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return 0;
	while (!found && total < 256 * 1024) {
		ssize_t n = read(fd, buf, sizeof(buf));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		total += (size_t)n;
		for (ssize_t i = 0; i < n; i++) {
			char c = buf[i];
			if (c == '\0') {
				/* next byte starts a new NAME=value entry */
				matching = 1;
				mpos = 0;
			} else if (matching && mpos < klen) {
				if (c == key[mpos])
					mpos++;
				else
					matching = 0;
			} else if (matching && mpos == klen) {
				found = 1; /* first byte of a non-empty value */
				break;
			}
		}
	}
	close(fd);
	return found;
}

/* Signal PID safely via pidfd after verifying starttime (no PID-reuse race). */
static int safe_signal_pid(pid_t pid, unsigned long long expect_start, int sig)
{
	unsigned long long cur_start = 0;

	if (pid <= 1 || pid == getpid())
		return -1;
	if (read_proc_stat(pid, NULL, NULL, &cur_start, NULL, NULL, 0) < 0)
		return -1;
	if (expect_start != 0 && cur_start != expect_start)
		return -1;

#ifdef P105_TASKMGR_TEST
	return (taskmgr_test_signal(pid, sig) == 0) ? 0 : -1;
#else
	int pfd = (int)syscall(SYS_pidfd_open, pid, 0);
	if (pfd >= 0) {
		/* Re-check starttime after opening pidfd to close the TOCTOU window */
		if (expect_start != 0) {
			unsigned long long check_start = 0;
			if (read_proc_stat(pid, NULL, NULL, &check_start, NULL, NULL, 0) < 0 ||
			    check_start != expect_start) {
				close(pfd);
				return -1;
			}
		}
		int rc = (int)syscall(SYS_pidfd_send_signal, pfd, sig, NULL, 0);
		close(pfd);
		return (rc == 0) ? 0 : -1;
	}

	/* Fallback ONLY when kernel lacks pidfd_open (never on ESRCH/EPERM) */
	if (errno == ENOSYS)
		return (kill(pid, sig) == 0) ? 0 : -1;
	return -1;
#endif
}

static const char *const PROTECTED_COMMS[] = {
	"p105-stage2", "init", "busybox",
	"labwc", "Xwayland", "waybar", "swaybg", "wvkbd-mobintl", "fuzzel",
	"autorotate", "osk-auto", "p105-osk-auto", "omarchy-osk-aut",
	"p105-taskmgr", "p105-taskmgr-ui", "omarchy-taskmgr", "omarchy-taskmg",
	"p105-menu", "omarchy-menu", "p105-standby",
	"task-killer", "p105-keys", "z2-boot", "screenpad", "fbkeyboard",
	"seatd", "udevd", "mdev", "dbus-daemon", "dbus-run-sessio",
	"dropbear", "sshd", "sftp-server", "login", "getty",
	"crond", "syslogd", "klogd", "acpid", "ntpd",
	"wpa_supplicant", "udhcpc", "dhcpcd", "bluetoothd",
	"pipewire", "pipewire-pulse", "wireplumber",
	NULL
};

static int is_protected_comm(const char *comm)
{
	for (int i = 0; PROTECTED_COMMS[i]; i++) {
		if (strcmp(comm, PROTECTED_COMMS[i]) == 0)
			return 1;
	}
	return 0;
}

/* Case-insensitive substring match */
static int ci_contains(const char *hay, const char *needle)
{
	size_t nlen;

	if (!hay || !needle || !*needle)
		return 0;
	nlen = strlen(needle);
	for (const char *p = hay; *p; p++) {
		size_t i = 0;
		while (i < nlen && p[i] &&
		       tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i]))
			i++;
		if (i == nlen)
			return 1;
	}
	return 0;
}

static void normalize_app_id(const char *app_id, char *out, size_t sz)
{
	const char *base = app_id;
	const char *dot;
	size_t i = 0;

	if (!app_id || !*app_id) {
		if (sz > 0)
			out[0] = '\0';
		return;
	}
	/* Reverse-DNS like org.mozilla.firefox -> firefox */
	dot = strrchr(app_id, '.');
	if (dot && dot[1] != '\0')
		base = dot + 1;
	while (base[i] && i + 1 < sz) {
		out[i] = (char)tolower((unsigned char)base[i]);
		i++;
	}
	out[i] = '\0';
}

static int proc_matches_app_id(const struct proc_info *p, const char *app_id)
{
	char norm[64];

	if (!app_id || !*app_id)
		return 0;
	normalize_app_id(app_id, norm, sizeof(norm));
	if (strlen(norm) < 2)
		return 0;
	if (strcasecmp(p->comm, norm) == 0 || ci_contains(p->comm, norm))
		return 1;
	if (ci_contains(p->cmdline, norm))
		return 1;
	return 0;
}

/* ---- Paused list persistence --------------------------------------------- */

static int paused_lock_acquire(void)
{
	int fd;

	ensure_run_dir();
	fd = open(PAUSED_LOCK_FILE, O_CREAT | O_RDWR | O_CLOEXEC, 0644);
	if (fd >= 0)
		(void)flock(fd, LOCK_EX);
	return fd;
}

static void paused_lock_release(int fd)
{
	if (fd >= 0) {
		(void)flock(fd, LOCK_UN);
		close(fd);
	}
}

static int load_paused(struct paused_entry *arr, int maxn)
{
	FILE *f = fopen(PAUSED_FILE, "r");
	char line[128];
	int n = 0;

	if (!f)
		return 0;
	while (n < maxn && fgets(line, sizeof(line), f)) {
		int pid = 0, af = 0;
		unsigned long long st = 0;
		char comm[32] = "";
		if (sscanf(line, "%d %llu %d %31s", &pid, &st, &af, comm) >= 3) {
			/*
			 * Keep an entry only while that process (same starttime)
			 * is still stopped: 'T'/'t', or 'D' (uninterruptible I/O
			 * with the SIGSTOP still pending; it turns 'T' when the
			 * I/O ends). A process that runs again (someone sent
			 * SIGCONT) or died is no longer paused, so its entry goes.
			 */
			unsigned long long cur_st = 0;
			char cur_state = 0;
			if (read_proc_stat((pid_t)pid, NULL, &cur_state, &cur_st,
					   NULL, NULL, 0) == 0 &&
			    cur_st == st &&
			    (cur_state == 'T' || cur_state == 't' || cur_state == 'D')) {
				arr[n].pid = (pid_t)pid;
				arr[n].starttime = st;
				arr[n].auto_frozen = (af >= FREEZE_MANUAL && af <= FREEZE_BLANKED)
					? af : FREEZE_PRESSURE;
				snprintf(arr[n].comm, sizeof(arr[n].comm), "%s", comm);
				n++;
			}
		}
	}
	fclose(f);
	return n;
}

static void save_paused(const struct paused_entry *arr, int n)
{
	char buf[MAX_PAUSED * 64];
	size_t off = 0;

	for (int i = 0; i < n && off + 64 < sizeof(buf); i++) {
		int w = snprintf(buf + off, sizeof(buf) - off, "%d %llu %d %s\n",
				 (int)arr[i].pid, arr[i].starttime,
				 arr[i].auto_frozen,
				 arr[i].comm[0] ? arr[i].comm : "?");
		if (w > 0)
			off += (size_t)w;
	}
	write_atomic(PAUSED_FILE, buf, off);
}

static void read_focused_file(char *out, size_t sz)
{
	int fd;
	ssize_t n;

	if (sz == 0)
		return;
	out[0] = '\0';
	fd = open(FOCUSED_FILE, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	n = read(fd, out, sz - 1);
	close(fd);
	if (n <= 0)
		return;
	while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r'))
		n--;
	out[n] = '\0';
}

/* ---- Snapshot /proc ------------------------------------------------------ */

static int find_proc_idx(const struct proc_info *procs, int n, pid_t pid)
{
	for (int i = 0; i < n; i++) {
		if (procs[i].pid == pid)
			return i;
	}
	return -1;
}

static int is_descendant_of_comm(const struct proc_info *procs, int n,
				 int idx, const char *anc_comm)
{
	int cur = idx;

	for (int depth = 0; depth < 16 && cur >= 0; depth++) {
		pid_t pp = procs[cur].ppid;
		if (pp <= 1)
			break;
		int pi = find_proc_idx(procs, n, pp);
		if (pi < 0)
			break;
		if (strcmp(procs[pi].comm, anc_comm) == 0)
			return 1;
		cur = pi;
	}
	return 0;
}

/*
 * 1 if idx or one of its ancestors (below PID 1) is a console/remote login,
 * a rescue shell or one of this project's helpers: getty, login, dropbear,
 * sshd, the ACM rescue busybox (/run/rescue/...), the glass-console shell, or
 * any p105-* / omarchy-* process. Their children are never session apps.
 */
static int in_excluded_tree(const struct proc_info *procs, int n, int idx)
{
	static const char *const tree_comms[] = {
		"getty", "login", "dropbear", "sshd", "busybox", NULL
	};
	int cur = idx;

	for (int depth = 0; depth < 32 && cur >= 0; depth++) {
		const struct proc_info *p = &procs[cur];
		for (int k = 0; tree_comms[k]; k++) {
			if (strcmp(p->comm, tree_comms[k]) == 0)
				return 1;
		}
		if (strncmp(p->comm, "p105-", 5) == 0 ||
		    strncmp(p->comm, "omarchy-", 8) == 0)
			return 1;
		if (strstr(p->cmdline, "/run/rescue/") ||
		    strstr(p->cmdline, "p105-glass-shell"))
			return 1;
		if (p->ppid <= 1)
			break;
		cur = find_proc_idx(procs, n, p->ppid);
	}
	return 0;
}

/*
 * Session app = may be frozen/killed automatically. labwc starts apps through
 * a double fork + setsid() (autostart and the Execute action), and p105-menu
 * uses `setsid app &`, so real apps are reparented to PID 1 and are NOT labwc
 * descendants. Accept either a labwc descendant, or a process that has
 * WAYLAND_DISPLAY in its environment, started no earlier than labwc, and is
 * not under a login/rescue/helper tree. Unreadable environ = not a session app.
 */
static int compute_session_app(const struct proc_info *procs, int n, int idx,
			       int have_labwc, unsigned long long labwc_start)
{
	const struct proc_info *p = &procs[idx];

	if (is_descendant_of_comm(procs, n, idx, "labwc"))
		return 1;
	if (!have_labwc || p->starttime < labwc_start)
		return 0;
	if (in_excluded_tree(procs, n, idx))
		return 0;
	return proc_has_wayland_env(p->pid);
}

static int scan_procs(struct proc_info *procs, int maxn, const char *focused_app,
		      const struct paused_entry *paused, int npaused)
{
	DIR *d = opendir(PROC_ROOT);
	struct dirent *e;
	int n = 0;
	pid_t my_pid = getpid();
	int have_labwc = 0;
	unsigned long long labwc_start = 0;

	if (!d)
		return 0;

	while (n < maxn && (e = readdir(d))) {
		pid_t pid;
		struct proc_info *p;

		if (!isdigit((unsigned char)e->d_name[0]))
			continue;
		pid = (pid_t)atoi(e->d_name);
		if (pid <= 1)
			continue;
		p = &procs[n];
		memset(p, 0, sizeof(*p));
		p->pid = pid;
		if (read_proc_stat(pid, &p->ppid, &p->state, &p->starttime,
				   &p->rss_kb, p->comm, sizeof(p->comm)) < 0)
			continue;
		/* Skip kernel threads and zombies */
		if (p->ppid == 2 || p->rss_kb == 0 || p->state == 'Z')
			continue;
		read_proc_cmdline(pid, p->cmdline, sizeof(p->cmdline));
		if (strcmp(p->comm, "labwc") == 0 &&
		    (!have_labwc || p->starttime < labwc_start)) {
			have_labwc = 1;
			labwc_start = p->starttime;
		}
		n++;
	}
	closedir(d);

	for (int i = 0; i < n; i++) {
		struct proc_info *p = &procs[i];
		int prot = 0;

		if (p->pid == my_pid || is_protected_comm(p->comm))
			prot = 1;
		/* Protect SSH sessions, ACM/glass getty rescue shells, and login shells */
		if (!prot && (strcmp(p->comm, "sh") == 0 || strcmp(p->comm, "ash") == 0 ||
			      strcmp(p->comm, "bash") == 0)) {
			if (p->ppid <= 1 ||
			    is_descendant_of_comm(procs, n, i, "dropbear") ||
			    is_descendant_of_comm(procs, n, i, "login") ||
			    is_descendant_of_comm(procs, n, i, "getty") ||
			    is_descendant_of_comm(procs, n, i, "sshd"))
				prot = 1;
		}
		if (!prot && (is_descendant_of_comm(procs, n, i, "dropbear") ||
			      is_descendant_of_comm(procs, n, i, "getty")))
			prot = 1;
		/* Protect the shell wrapper launched by desktop-labwc */
		if (!prot && strcmp(p->comm, "sh") == 0 &&
		    strstr(p->cmdline, "dbus-run-session labwc"))
			prot = 1;

		p->is_protected = prot;
		p->is_session_app = prot ? 0 :
			compute_session_app(procs, n, i, have_labwc, labwc_start);
		p->is_focused = proc_matches_app_id(p, focused_app);
		p->is_paused = (p->state == 'T') ? 1 : 0;
		for (int j = 0; j < npaused; j++) {
			if (paused[j].pid == p->pid &&
			    paused[j].starttime == p->starttime) {
				p->is_paused = 1;
				p->is_auto_paused = paused[j].auto_frozen;
				break;
			}
		}
	}

	return n;
}

/* ---- Waybar event-driven notification ------------------------------------ */

static int proc_catches_signal(pid_t pid, int sig)
{
	char path[256], line[128];
	FILE *f;
	unsigned long long mask = 0;

	if (sig <= 0 || sig > 64)
		return 0;
	snprintf(path, sizeof(path), PROC_ROOT "/%d/status", (int)pid);
	f = fopen(path, "r");
	if (!f)
		return 0;
	while (fgets(line, sizeof(line), f)) {
		if (strncmp(line, "SigCgt:", 7) == 0) {
			mask = strtoull(line + 7, NULL, 16);
			break;
		}
	}
	fclose(f);
	return ((mask >> (sig - 1)) & 1ULL) != 0;
}

static int waybar_rt_signal(void)
{
	/* Alpine/musl waybar uses SIGRTMIN=35; static glibc builds have SIGRTMIN=34. */
	if (access("/lib/ld-musl-armhf.so.1", F_OK) == 0)
		return 35 + 9;
	return WAYBAR_SIGNAL;
}

static void signal_waybar_if_awake(void)
{
	DIR *d = opendir(PROC_ROOT);
	struct dirent *e;
	int sig = waybar_rt_signal();

	if (!d)
		return;
	while ((e = readdir(d))) {
		pid_t pid;
		char state = 0, comm[32] = "";
		if (!isdigit((unsigned char)e->d_name[0]))
			continue;
		pid = (pid_t)atoi(e->d_name);
		if (read_proc_stat(pid, NULL, &state, NULL, NULL, comm, sizeof(comm)) == 0 &&
		    strcmp(comm, "waybar") == 0 && state != 'T' &&
		    proc_catches_signal(pid, sig)) {
#ifdef P105_TASKMGR_TEST
			taskmgr_test_signal(pid, sig);
#else
			kill(pid, sig);
#endif
		}
	}
	closedir(d);
}

static void format_waybar_json(const struct mem_info *m, enum pressure_level lvl,
			       int npaused, char *out, size_t sz)
{
	const char *cls = "calm";
	char text[64];
	long avail_mb = m->avail_kb / 1024;
	long total_mb = m->total_kb / 1024;
	long swap_used_mb = (m->swap_total_kb - m->swap_free_kb) / 1024;
	long swap_total_mb = m->swap_total_kb / 1024;

	if (lvl >= LVL_CRITICAL) {
		cls = "critical";
		if (npaused > 0)
			snprintf(text, sizeof(text), "\xef\x81\x8c %d  %ldM", npaused, avail_mb);
		else
			snprintf(text, sizeof(text), "\xef\x8b\x9b %ldM", avail_mb);
	} else if (lvl == LVL_ELEVATED) {
		cls = "elevated";
		if (npaused > 0)
			snprintf(text, sizeof(text), "\xef\x81\x8c %d  %ldM", npaused, avail_mb);
		else
			snprintf(text, sizeof(text), "\xef\x8b\x9b %ldM", avail_mb);
	} else if (npaused > 0) {
		cls = "paused";
		snprintf(text, sizeof(text), "\xef\x81\x8c %d", npaused);
	} else {
		/* Subtle microchip icon when calm & nothing paused */
		snprintf(text, sizeof(text), "\xef\x8b\x9b");
	}

	snprintf(out, sz,
		 "{\"text\":\"%s\",\"class\":\"%s\","
		 "\"tooltip\":\"RAM avail: %ld / %ld MiB | Swap: %ld / %ld MiB | Paused: %d\"}\n",
		 text, cls, avail_mb, total_mb, swap_used_mb, swap_total_mb, npaused);
}

static void refresh_waybar_state(enum pressure_level lvl)
{
	struct mem_info m;
	struct paused_entry paused[MAX_PAUSED];
	char json[384];
	int npaused;

	if (read_mem_info(&m) < 0)
		return;
	npaused = load_paused(paused, MAX_PAUSED);
	format_waybar_json(&m, lvl, npaused, json, sizeof(json));
	write_atomic(STATE_FILE, json, strlen(json));
	signal_waybar_if_awake();
}

/* ---- Freeze / Thaw / Kill on process families ---------------------------- */

static int collect_family(const struct proc_info *procs, int n, pid_t root_pid,
			  int *indices, int max_idx)
{
	int root_i = find_proc_idx(procs, n, root_pid);
	int count = 0;

	if (root_i < 0 || procs[root_i].is_protected)
		return 0;
	indices[count++] = root_i;

	/* BFS for non-protected descendants */
	for (int q = 0; q < count && count < max_idx; q++) {
		pid_t parent = procs[indices[q]].pid;
		for (int i = 0; i < n && count < max_idx; i++) {
			if (procs[i].ppid == parent && !procs[i].is_protected) {
				int seen = 0;
				for (int k = 0; k < count; k++) {
					if (indices[k] == i) {
						seen = 1;
						break;
					}
				}
				if (!seen)
					indices[count++] = i;
			}
		}
	}
	return count;
}

static int family_has_focused(const struct proc_info *procs,
			      const int *fam, int nf)
{
	for (int k = 0; k < nf; k++) {
		if (procs[fam[k]].is_focused)
			return 1;
	}
	return 0;
}

static int is_gui_session_app(const struct proc_info *procs, int n, int idx)
{
	/*
	 * Allow-list for automatic freeze/kill (see compute_session_app()):
	 * labwc descendants and setsid-orphaned apps of the labwc session.
	 * Console gettys, USB-ACM rescue shells, SSH jobs, this project's
	 * helpers and system services are never automatically stopped or
	 * killed.
	 */
	(void)n;
	return idx >= 0 && procs[idx].is_session_app;
}

static int freeze_family(pid_t root_pid, int auto_frozen)
{
	static struct proc_info procs[MAX_PROCS];
	static struct paused_entry paused[MAX_PAUSED];
	int fam[64];
	char focused[128];
	int npaused, nprocs, nfam, froze = 0;
	int lfd = paused_lock_acquire();

	read_focused_file(focused, sizeof(focused));
	npaused = load_paused(paused, MAX_PAUSED);
	nprocs = scan_procs(procs, MAX_PROCS, focused, paused, npaused);
	nfam = collect_family(procs, nprocs, root_pid, fam, 64);
	if (nfam == 0) {
		paused_lock_release(lfd);
		return -1;
	}

	/* Stop children before parent so parent cannot respawn during stop */
	for (int i = nfam - 1; i >= 0; i--) {
		const struct proc_info *p = &procs[fam[i]];
		if (safe_signal_pid(p->pid, p->starttime, SIGSTOP) == 0) {
			/*
			 * Wait (up to 100 ms) for the task to reach 'T': load_paused()
			 * keeps only entries whose process is stopped (or in 'D' with
			 * the stop pending), so give a busy CPU time to deliver it.
			 */
			for (int w = 0; w < 100; w++) {
				char st = 0;
				if (read_proc_stat(p->pid, NULL, &st, NULL, NULL, NULL, 0) < 0 ||
				    st == 'T' || st == 't' || st == 'D')
					break;
				usleep(1000);
			}
			froze++;
			int exists = 0;
			for (int j = 0; j < npaused; j++) {
				if (paused[j].pid == p->pid &&
				    paused[j].starttime == p->starttime) {
					exists = 1;
					/* Manual pause overrides auto flag */
					if (auto_frozen == FREEZE_MANUAL)
						paused[j].auto_frozen = FREEZE_MANUAL;
					break;
				}
			}
			if (!exists && npaused < MAX_PAUSED) {
				paused[npaused].pid = p->pid;
				paused[npaused].starttime = p->starttime;
				paused[npaused].auto_frozen = auto_frozen;
				snprintf(paused[npaused].comm,
					 sizeof(paused[npaused].comm), "%s", p->comm);
				npaused++;
			}
		}
	}
	if (froze > 0)
		save_paused(paused, npaused);
	paused_lock_release(lfd);
	return (froze > 0) ? froze : -1;
}

static int thaw_family(pid_t root_pid)
{
	static struct proc_info procs[MAX_PROCS];
	static struct paused_entry paused[MAX_PAUSED];
	int fam[64];
	char focused[128];
	int npaused, nprocs, nfam, thawed = 0;
	int lfd = paused_lock_acquire();

	read_focused_file(focused, sizeof(focused));
	npaused = load_paused(paused, MAX_PAUSED);
	nprocs = scan_procs(procs, MAX_PROCS, focused, paused, npaused);
	nfam = collect_family(procs, nprocs, root_pid, fam, 64);

	if (nfam == 0) {
		/* Fallback: directly try thawing the exact PID if not protected */
		int idx = find_proc_idx(procs, nprocs, root_pid);
		if (idx >= 0 && !procs[idx].is_protected) {
			fam[0] = idx;
			nfam = 1;
		}
	}

	for (int i = 0; i < nfam; i++) {
		const struct proc_info *p = &procs[fam[i]];
		if (safe_signal_pid(p->pid, p->starttime, SIGCONT) == 0)
			thawed++;
		for (int j = 0; j < npaused; ) {
			if (paused[j].pid == p->pid) {
				paused[j] = paused[--npaused];
			} else {
				j++;
			}
		}
	}
	save_paused(paused, npaused);
	paused_lock_release(lfd);
	return thawed;
}

/*
 * Thaw only the members of root_pid's family that are recorded with `reason`
 * (used by the pressure auto-resume): processes in the same family that the
 * user paused by hand, or that were frozen on minimize/blank, stay stopped.
 */
static int thaw_family_reason(pid_t root_pid, int reason)
{
	static struct proc_info procs[MAX_PROCS];
	static struct paused_entry paused[MAX_PAUSED];
	int fam[64];
	char focused[128];
	int npaused, nprocs, nfam, thawed = 0, changed = 0;
	int lfd = paused_lock_acquire();

	read_focused_file(focused, sizeof(focused));
	npaused = load_paused(paused, MAX_PAUSED);
	nprocs = scan_procs(procs, MAX_PROCS, focused, paused, npaused);
	nfam = collect_family(procs, nprocs, root_pid, fam, 64);

	for (int j = 0; j < npaused; ) {
		int member = 0;

		if (paused[j].auto_frozen != reason) {
			j++;
			continue;
		}
		for (int i = 0; i < nfam; i++) {
			if (procs[fam[i]].pid == paused[j].pid &&
			    procs[fam[i]].starttime == paused[j].starttime) {
				member = 1;
				break;
			}
		}
		/* Family not found (e.g. root vanished): match the exact PID */
		if (!member && nfam == 0 && paused[j].pid == root_pid)
			member = 1;
		if (!member) {
			j++;
			continue;
		}
		if (safe_signal_pid(paused[j].pid, paused[j].starttime, SIGCONT) == 0)
			thawed++;
		paused[j] = paused[--npaused];
		changed = 1;
	}
	if (changed)
		save_paused(paused, npaused);
	paused_lock_release(lfd);
	return thawed;
}

static int thaw_all_paused(int only_auto)
{
	static struct paused_entry paused[MAX_PAUSED];
	static struct paused_entry remain[MAX_PAUSED];
	int lfd = paused_lock_acquire();
	int npaused = load_paused(paused, MAX_PAUSED);
	int kept = 0, thawed = 0;

	for (int i = 0; i < npaused; i++) {
		if (only_auto && paused[i].auto_frozen == FREEZE_MANUAL) {
			remain[kept++] = paused[i];
			continue;
		}
		if (safe_signal_pid(paused[i].pid, paused[i].starttime, SIGCONT) == 0)
			thawed++;
	}
	save_paused(remain, kept);
	paused_lock_release(lfd);
	return thawed;
}

static int thaw_by_reason(int reason)
{
	static struct paused_entry paused[MAX_PAUSED];
	static struct paused_entry remain[MAX_PAUSED];
	int lfd = paused_lock_acquire();
	int npaused = load_paused(paused, MAX_PAUSED);
	int kept = 0, thawed = 0;

	for (int i = 0; i < npaused; i++) {
		if (paused[i].auto_frozen != reason) {
			remain[kept++] = paused[i];
			continue;
		}
		if (safe_signal_pid(paused[i].pid, paused[i].starttime, SIGCONT) == 0)
			thawed++;
	}
	if (kept != npaused)
		save_paused(remain, kept);
	paused_lock_release(lfd);
	return thawed;
}

static int is_screen_blanked(void)
{
	char buf[32];
	int fd = open(BL_POWER_PATH, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return 0;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return 0;
	buf[n] = '\0';
	return atoi(buf) != 0;
}

static int kill_family(pid_t root_pid)
{
	static struct proc_info procs[MAX_PROCS];
	static struct paused_entry paused[MAX_PAUSED];
	int fam[64];
	pid_t pids[64];
	unsigned long long starts[64];
	char focused[128];
	int npaused, nprocs, nfam;
	int lfd = paused_lock_acquire();

	read_focused_file(focused, sizeof(focused));
	npaused = load_paused(paused, MAX_PAUSED);
	nprocs = scan_procs(procs, MAX_PROCS, focused, paused, npaused);
	nfam = collect_family(procs, nprocs, root_pid, fam, 64);
	if (nfam == 0) {
		paused_lock_release(lfd);
		return -1;
	}

	/* Thaw first (frozen processes cannot handle SIGTERM), then SIGTERM */
	for (int i = 0; i < nfam; i++) {
		pids[i] = procs[fam[i]].pid;
		starts[i] = procs[fam[i]].starttime;
		safe_signal_pid(pids[i], starts[i], SIGCONT);
		safe_signal_pid(pids[i], starts[i], SIGTERM);
		for (int j = 0; j < npaused; ) {
			if (paused[j].pid == pids[i])
				paused[j] = paused[--npaused];
			else
				j++;
		}
	}
	save_paused(paused, npaused);
	paused_lock_release(lfd);

	/* Wait up to 2.5 s for graceful exit, then escalate to SIGKILL */
	for (int step = 0; step < 25; step++) {
		int alive = 0;
		usleep(100000);
		for (int i = 0; i < nfam; i++) {
			unsigned long long st = 0;
			if (read_proc_stat(pids[i], NULL, NULL, &st, NULL, NULL, 0) == 0 &&
			    st == starts[i])
				alive++;
		}
		if (alive == 0)
			return 0;
	}
	for (int i = 0; i < nfam; i++)
		safe_signal_pid(pids[i], starts[i], SIGKILL);
	return 0;
}

/* ---- Raw Wayland zwlr_foreign_toplevel_manager_v1 client ----------------- */

static int wl_write_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = buf;

	while (len > 0) {
		ssize_t n = write(fd, p, len);
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static int wl_send_msg(int fd, uint32_t oid, uint16_t op,
		       const uint32_t *words, size_t nwords)
{
	uint32_t msg[64];
	size_t bytes = (2 + nwords) * 4;

	if (nwords + 2 > sizeof(msg) / sizeof(msg[0]))
		return -1;
	msg[0] = oid;
	msg[1] = ((uint32_t)bytes << 16) | op;
	if (nwords > 0)
		memcpy(&msg[2], words, nwords * 4);
	return wl_write_all(fd, msg, bytes);
}

static int wl_send_bind(int fd, uint32_t name, const char *iface,
			uint32_t ver, uint32_t new_id)
{
	uint32_t words[32];
	size_t slen = strlen(iface) + 1;
	size_t swords = (slen + 3) / 4;
	size_t idx = 0;

	if (swords + 4 > sizeof(words) / sizeof(words[0]))
		return -1;
	memset(words, 0, sizeof(words));
	words[idx++] = name;
	words[idx++] = (uint32_t)slen;
	memcpy(&words[idx], iface, slen);
	idx += swords;
	words[idx++] = ver;
	words[idx++] = new_id;
	return wl_send_msg(fd, WL_REGISTRY_ID, 0, words, idx);
}

static int wl_connect_once(void)
{
	const char *xdg = getenv("XDG_RUNTIME_DIR");
	const char *disp = getenv("WAYLAND_DISPLAY");
	struct sockaddr_un sa;
	int fd;

	if (!xdg || !*xdg)
		xdg = "/tmp/xdg-0";
	if (!disp || !*disp)
		disp = "wayland-0";
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	if (disp[0] == '/')
		snprintf(sa.sun_path, sizeof(sa.sun_path), "%s", disp);
	else
		snprintf(sa.sun_path, sizeof(sa.sun_path), "%s/%s", xdg, disp);

	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
	if (fd < 0)
		return -1;
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		close(fd);
		return -1;
	}
	/* Handshake: get_registry + sync */
	uint32_t reg_id = WL_REGISTRY_ID;
	uint32_t sync_id = WL_SYNC_ID;
	if (wl_send_msg(fd, WL_DISPLAY_ID, 1, &reg_id, 1) < 0 ||
	    wl_send_msg(fd, WL_DISPLAY_ID, 0, &sync_id, 1) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static struct toplevel *tl_find(struct toplevel *tls, uint32_t id)
{
	for (int i = 0; i < MAX_TOPLEVELS; i++) {
		if (tls[i].in_use && tls[i].id == id)
			return &tls[i];
	}
	return NULL;
}

static struct toplevel *tl_alloc(struct toplevel *tls, uint32_t id)
{
	struct toplevel *t = tl_find(tls, id);
	if (t)
		return t;
	for (int i = 0; i < MAX_TOPLEVELS; i++) {
		if (!tls[i].in_use) {
			memset(&tls[i], 0, sizeof(tls[i]));
			tls[i].in_use = 1;
			tls[i].id = id;
			return &tls[i];
		}
	}
	return NULL;
}

static void tl_update_focused(struct toplevel *tls, char *focused_app,
			      size_t sz, int *focus_changed)
{
	char next[128] = "";

	for (int i = 0; i < MAX_TOPLEVELS; i++) {
		if (tls[i].in_use && tls[i].activated && tls[i].app_id[0]) {
			snprintf(next, sizeof(next), "%s", tls[i].app_id);
			break;
		}
	}
	if (strcmp(focused_app, next) != 0) {
		snprintf(focused_app, sz, "%s", next);
		write_atomic(FOCUSED_FILE, focused_app, strlen(focused_app));
		*focus_changed = 1;
	}
}

static int wl_process_events(int wl_fd, uint8_t *buf, size_t *buflen, size_t bufcap,
			     int *ftm_bound, struct toplevel *tls,
			     char *focused_app, size_t focused_sz,
			     int *focus_changed, int *unmin_changed)
{
	ssize_t r = read(wl_fd, buf + *buflen, bufcap - *buflen);
	if (r < 0) {
		if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
			return 0;
		return -1;
	}
	if (r == 0)
		return -1;
	*buflen += (size_t)r;

	size_t off = 0;
	while (off + 8 <= *buflen) {
		uint32_t oid, hdr, size, op;
		memcpy(&oid, buf + off, 4);
		memcpy(&hdr, buf + off + 4, 4);
		size = hdr >> 16;
		op = hdr & 0xffffu;
		if (size < 8 || size > bufcap)
			return -1;
		if (off + size > *buflen)
			break;

		const uint8_t *pay = buf + off + 8;
		size_t plen = size - 8;

		if (oid == WL_REGISTRY_ID && op == 0 && plen >= 12) {
			/* global(uint name, string iface, uint ver) */
			uint32_t name, slen, ver;
			memcpy(&name, pay, 4);
			memcpy(&slen, pay + 4, 4);
			if (slen > 0 && slen <= plen - 12) {
				size_t sbytes = (((size_t)slen + 3u) / 4u) * 4u;
				if (sbytes <= plen - 12) {
					const char *iface = (const char *)(pay + 8);
					memcpy(&ver, pay + 8 + sbytes, 4);
					if (!*ftm_bound &&
					    strncmp(iface, "zwlr_foreign_toplevel_manager_v1",
						    slen - 1) == 0 &&
					    slen - 1 == strlen("zwlr_foreign_toplevel_manager_v1")) {
						uint32_t bind_ver = (ver > 3) ? 3 : ver;
						wl_send_bind(wl_fd, name,
							     "zwlr_foreign_toplevel_manager_v1",
							     bind_ver, WL_FTM_ID);
						*ftm_bound = 1;
					}
				}
			}
		} else if (oid == WL_FTM_ID && op == 0 && plen >= 4) {
			/* toplevel(new_id id) */
			uint32_t tid;
			memcpy(&tid, pay, 4);
			tl_alloc(tls, tid);
		} else {
			struct toplevel *t = tl_find(tls, oid);
			if (t) {
				if (op == 0 && plen >= 4) {
					/* title(string) */
					uint32_t slen;
					memcpy(&slen, pay, 4);
					if (slen > 0 && (size_t)slen <= plen - 4) {
						size_t cp = (size_t)slen - 1;
						if (cp >= sizeof(t->pend_title))
							cp = sizeof(t->pend_title) - 1;
						memcpy(t->pend_title, pay + 4, cp);
						t->pend_title[cp] = '\0';
					}
				} else if (op == 1 && plen >= 4) {
					/* app_id(string) */
					uint32_t slen;
					memcpy(&slen, pay, 4);
					if (slen > 0 && (size_t)slen <= plen - 4) {
						size_t cp = (size_t)slen - 1;
						if (cp >= sizeof(t->pend_app_id))
							cp = sizeof(t->pend_app_id) - 1;
						memcpy(t->pend_app_id, pay + 4, cp);
						t->pend_app_id[cp] = '\0';
					}
				} else if (op == 4 && plen >= 4) {
					/* state(array of uint32) */
					uint32_t alen;
					memcpy(&alen, pay, 4);
					t->pend_activated = 0;
					t->pend_minimized = 0;
					if ((size_t)alen <= plen - 4) {
						for (size_t k = 0; k + 4 <= (size_t)alen; k += 4) {
							uint32_t st;
							memcpy(&st, pay + 4 + k, 4);
							if (st == 1) /* MINIMIZED */
								t->pend_minimized = 1;
							else if (st == 2) /* ACTIVATED */
								t->pend_activated = 1;
						}
					}
				} else if (op == 5) {
					/* done() */
					int was_min = t->minimized;
					snprintf(t->title, sizeof(t->title), "%s", t->pend_title);
					snprintf(t->app_id, sizeof(t->app_id), "%s", t->pend_app_id);
					t->activated = t->pend_activated;
					t->minimized = t->pend_minimized;
					if (t->minimized && !was_min) {
						t->minimized_since = now_ms();
					} else if (!t->minimized) {
						t->minimized_since = 0;
						if (was_min)
							*unmin_changed = 1;
					}
					tl_update_focused(tls, focused_app, focused_sz, focus_changed);
				} else if (op == 6) {
					/* closed() -> send destroy (opcode 7) */
					wl_send_msg(wl_fd, oid, 7, NULL, 0);
					t->in_use = 0;
					tl_update_focused(tls, focused_app, focused_sz, focus_changed);
				}
			}
		}

		off += size;
	}

	if (off > 0) {
		memmove(buf, buf + off, *buflen - off);
		*buflen -= off;
	}
	return 0;
}

/* ---- Watchdog tick & daemon loop ----------------------------------------- */

static void compute_thresholds(long total_kb, long *elev_enter, long *elev_exit,
			       long *crit_enter, long *crit_exit,
			       long *resume_avail)
{
	/* Tuned for 477 MiB iPad (96 / 120 / 64 / 96 / 115 MiB), scales gently */
	long e_in = total_kb * 20 / 100;
	long e_out = total_kb * 25 / 100;
	long c_in = total_kb * 13 / 100;
	long c_out = total_kb * 20 / 100;
	long res = total_kb * 24 / 100;

	if (e_in < 96 * 1024) e_in = 96 * 1024;
	if (e_out < 120 * 1024) e_out = 120 * 1024;
	if (c_in < 64 * 1024) c_in = 64 * 1024;
	if (c_out < 96 * 1024) c_out = 96 * 1024;
	if (res < 115 * 1024) res = 115 * 1024;

	*elev_enter = e_in;
	*elev_exit = e_out;
	*crit_enter = c_in;
	*crit_exit = c_out;
	*resume_avail = res;
}

/* Find largest unfocused, unpaused, non-protected labwc user app family */
static pid_t pick_heaviest_victim(const struct proc_info *procs, int n,
				  int allow_paused, long min_rss_kb)
{
	pid_t best_pid = -1;
	long best_rss = min_rss_kb - 1;

	for (int i = 0; i < n; i++) {
		const struct proc_info *p = &procs[i];
		if (p->is_protected || p->is_focused)
			continue;
		if (!is_gui_session_app(procs, n, i))
			continue;
		if (!allow_paused && p->is_paused)
			continue;
		/* Prefer the top-most non-protected ancestor in a process tree */
		int pi = find_proc_idx(procs, n, p->ppid);
		if (pi >= 0 && !procs[pi].is_protected)
			continue;
		/* Sum RSS of the whole non-protected family; skip if any member is focused */
		int fam[64];
		int nf = collect_family(procs, n, p->pid, fam, 64);
		if (nf == 0 || family_has_focused(procs, fam, nf))
			continue;
		long fam_rss = 0;
		for (int k = 0; k < nf; k++)
			fam_rss += procs[fam[k]].rss_kb;
		if (fam_rss > best_rss) {
			best_rss = fam_rss;
			best_pid = p->pid;
		}
	}
	return best_pid;
}

static void resume_focused_or_visible_if_paused(const struct toplevel *tls,
						const char *focused_app)
{
	static struct proc_info procs[MAX_PROCS];
	static struct paused_entry paused[MAX_PAUSED];
	int npaused, nprocs, resumed = 0;

	npaused = load_paused(paused, MAX_PAUSED);
	if (npaused == 0)
		return;
	nprocs = scan_procs(procs, MAX_PROCS, focused_app ? focused_app : "",
			    paused, npaused);
	for (int i = 0; i < nprocs; i++) {
		if (!procs[i].is_paused)
			continue;
		int wake = 0;
		const char *why = "focus";
		if (procs[i].is_focused) {
			wake = 1;
		} else if (procs[i].is_auto_paused == FREEZE_MINIMIZED && tls) {
			for (int k = 0; k < MAX_TOPLEVELS; k++) {
				if (tls[k].in_use && !tls[k].minimized &&
				    tls[k].app_id[0] &&
				    proc_matches_app_id(&procs[i], tls[k].app_id)) {
					wake = 1;
					why = "unminimize";
					break;
				}
			}
		}
		if (wake) {
			fprintf(stderr, "p105-taskmgr: %s woke %s (pid %d)\n",
				why, procs[i].comm, (int)procs[i].pid);
			if (thaw_family(procs[i].pid) > 0)
				resumed++;
		}
	}
	if (resumed > 0)
		refresh_waybar_state(LVL_CALM);
}

static int freeze_minimized_apps(const struct toplevel *tls,
				 const char *focused_app, int64_t now)
{
	static struct proc_info procs[MAX_PROCS];
	static struct paused_entry paused[MAX_PAUSED];
	int npaused = load_paused(paused, MAX_PAUSED);
	int nprocs = scan_procs(procs, MAX_PROCS, focused_app, paused, npaused);
	int froze_apps = 0;

	for (int i = 0; i < MAX_TOPLEVELS; i++) {
		if (!tls[i].in_use || !tls[i].minimized || tls[i].activated ||
		    !tls[i].app_id[0])
			continue;
		if (tls[i].minimized_since <= 0 ||
		    now - tls[i].minimized_since < MINIMIZE_GRACE_MS)
			continue;

		/* Skip if any other window of the same app is still visible/active */
		int has_visible = 0;
		for (int j = 0; j < MAX_TOPLEVELS; j++) {
			if (!tls[j].in_use || !tls[j].app_id[0])
				continue;
			if (strcasecmp(tls[j].app_id, tls[i].app_id) == 0 &&
			    (!tls[j].minimized || tls[j].activated)) {
				has_visible = 1;
				break;
			}
		}
		if (has_visible)
			continue;

		for (int p = 0; p < nprocs; p++) {
			if (procs[p].is_protected || procs[p].is_focused ||
			    procs[p].is_paused)
				continue;
			if (!is_gui_session_app(procs, nprocs, p))
				continue;
			int pi = find_proc_idx(procs, nprocs, procs[p].ppid);
			if (pi >= 0 && !procs[pi].is_protected)
				continue;
			if (proc_matches_app_id(&procs[p], tls[i].app_id)) {
				int fam[64];
				int nf = collect_family(procs, nprocs, procs[p].pid, fam, 64);
				if (nf == 0 || family_has_focused(procs, fam, nf))
					continue;
				if (freeze_family(procs[p].pid, FREEZE_MINIMIZED) > 0) {
					fprintf(stderr,
						"p105-taskmgr: minimized -> froze %s (pid %d)\n",
						procs[p].comm, (int)procs[p].pid);
					procs[p].is_paused = 1;
					froze_apps++;
				}
			}
		}
	}
	return froze_apps;
}

static int freeze_all_for_blank(const char *focused_app)
{
	static struct proc_info procs[MAX_PROCS];
	static struct paused_entry paused[MAX_PAUSED];
	int npaused = load_paused(paused, MAX_PAUSED);
	int nprocs = scan_procs(procs, MAX_PROCS, focused_app, paused, npaused);
	int count = 0;

	for (int i = 0; i < nprocs; i++) {
		const struct proc_info *p = &procs[i];
		if (p->is_protected || p->is_paused)
			continue;
		if (!is_gui_session_app(procs, nprocs, i))
			continue;
		int pi = find_proc_idx(procs, nprocs, p->ppid);
		if (pi >= 0 && !procs[pi].is_protected)
			continue;
		if (freeze_family(p->pid, FREEZE_BLANKED) > 0)
			count++;
	}
	return count;
}

/*
 * Healthy-RAM auto-resume step: pick the first pressure-frozen entry, walk up
 * to the top of its unprotected family and thaw the members of that family
 * that were frozen for pressure (TU-L5). Returns 1 if a pressure entry was
 * handled, 0 if there was none.
 */
static int resume_one_pressure_family(const char *focused_app, long avail_kb)
{
	static struct proc_info procs[MAX_PROCS];
	static struct paused_entry paused[MAX_PAUSED];
	int npaused = load_paused(paused, MAX_PAUSED);
	int nprocs = scan_procs(procs, MAX_PROCS, focused_app ? focused_app : "",
				paused, npaused);

	for (int i = 0; i < npaused; i++) {
		if (paused[i].auto_frozen != FREEZE_PRESSURE)
			continue;
		pid_t root_pid = paused[i].pid;
		int cur = find_proc_idx(procs, nprocs, root_pid);
		for (int d = 0; d < 16 && cur >= 0; d++) {
			int pi = find_proc_idx(procs, nprocs, procs[cur].ppid);
			if (pi < 0 || procs[pi].is_protected)
				break;
			cur = pi;
			root_pid = procs[cur].pid;
		}
		fprintf(stderr,
			"p105-taskmgr: healthy (avail=%ldM) auto-resuming family %s (pid %d)\n",
			avail_kb / 1024,
			cur >= 0 ? procs[cur].comm : paused[i].comm,
			(int)root_pid);
		thaw_family_reason(root_pid, FREEZE_PRESSURE);
		return 1;
	}
	return 0;
}

static void set_defensive_oom_adj(void)
{
	int fd = open(PROC_ROOT "/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		(void)!write(fd, "-500\n", 5);
		close(fd);
	}
}

/*
 * Single instance: take a non-blocking exclusive flock on PID_FILE and keep
 * the fd open for the daemon's lifetime (the kernel drops the lock when the
 * process dies, even on SIGKILL). The file is rewritten in place, never
 * renamed or unlinked, so every daemon locks the same inode.
 * Returns the locked fd, or -1 (message printed) if another daemon holds it.
 */
static int daemon_lock_acquire(void)
{
	char buf[32], pid_s[32];
	int fd, len;

	ensure_run_dir();
	fd = open(PID_FILE, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
	if (fd < 0) {
		fprintf(stderr, "p105-taskmgr: cannot open %s: %s\n", PID_FILE,
			strerror(errno));
		return -1;
	}
	while (flock(fd, LOCK_EX | LOCK_NB) < 0) {
		ssize_t n;

		if (errno == EINTR)
			continue;
		if (errno != EWOULDBLOCK) {
			fprintf(stderr, "p105-taskmgr: cannot lock %s: %s\n", PID_FILE,
				strerror(errno));
			close(fd);
			return -1;
		}
		n = pread(fd, buf, sizeof(buf) - 1, 0);
		buf[n > 0 ? n : 0] = '\0';
		buf[strcspn(buf, "\r\n")] = '\0';
		fprintf(stderr,
			"p105-taskmgr: another daemon is already running (pid %s); exiting\n",
			buf[0] ? buf : "?");
		close(fd);
		return -1;
	}
	len = snprintf(pid_s, sizeof(pid_s), "%d\n", (int)getpid());
	if (ftruncate(fd, 0) < 0 || pwrite(fd, pid_s, (size_t)len, 0) != len)
		fprintf(stderr, "p105-taskmgr: warning: cannot write %s\n", PID_FILE);
	return fd;
}

static int cmd_daemon(void)
{
	static uint8_t wl_buf[16384];
	size_t wl_buflen = 0;
	int wl_fd = -1, ftm_bound = 0, lock_fd;
	static struct toplevel tls[MAX_TOPLEVELS];
	char focused_app[128] = "";
	char last_json[384] = "";
	enum pressure_level lvl = LVL_CALM;
	int crit_streak = 0, emerg_streak = 0, ok_streak = 0;
	int was_blanked = 0, blank_ticks = 0;
	int64_t next_tick = 0, next_wl_retry = 0;
	struct sigaction sa;

	setvbuf(stderr, NULL, _IOLBF, 0);
	/* Lock first: a second daemon must exit before it thaws or changes anything */
	lock_fd = daemon_lock_acquire();
	if (lock_fd < 0)
		return 1;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sigaction(SIGTERM, &sa, NULL);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGHUP, &sa, NULL);
	signal(SIGPIPE, SIG_IGN);
	set_defensive_oom_adj();

	/* Recover any auto-frozen apps left stopped by a prior crash/restart */
	{
		int recovered = thaw_all_paused(1);
		if (recovered > 0)
			fprintf(stderr, "p105-taskmgr: thawed %d stale auto-frozen process(es) on startup\n",
				recovered);
	}
	memset(tls, 0, sizeof(tls));

	fprintf(stderr, "p105-taskmgr: daemon started (pid %d)\n", (int)getpid());

	while (!g_quit) {
		int64_t now = now_ms();

		if (wl_fd < 0 && now >= next_wl_retry) {
			wl_fd = wl_connect_once();
			wl_buflen = 0;
			ftm_bound = 0;
			memset(tls, 0, sizeof(tls));
			if (wl_fd >= 0)
				fprintf(stderr, "p105-taskmgr: connected to Wayland toplevel tracker\n");
			else
				next_wl_retry = now + 5000;
		}

		int timeout = (int)(next_tick - now);
		if (timeout < 0)
			timeout = 0;
		if (timeout > TICK_MS)
			timeout = TICK_MS;

		if (wl_fd >= 0) {
			struct pollfd pfd = { .fd = wl_fd, .events = POLLIN };
			int pr = poll(&pfd, 1, timeout);
			if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR))) {
				int focus_changed = 0, unmin_changed = 0;
				if (wl_process_events(wl_fd, wl_buf, &wl_buflen,
						      sizeof(wl_buf), &ftm_bound,
						      tls, focused_app,
						      sizeof(focused_app),
						      &focus_changed,
						      &unmin_changed) < 0) {
					close(wl_fd);
					wl_fd = -1;
					next_wl_retry = now_ms() + 3000;
				} else if (focus_changed || unmin_changed) {
					resume_focused_or_visible_if_paused(tls, focused_app);
				}
			}
		} else {
			if (timeout > 0)
				usleep((useconds_t)timeout * 1000u);
		}

		now = now_ms();
		if (now < next_tick)
			continue;
		next_tick = now + TICK_MS;

		struct mem_info m;
		if (read_mem_info(&m) < 0)
			continue;

		long elev_in, elev_out, crit_in, crit_out, resume_avail;
		compute_thresholds(m.total_kb, &elev_in, &elev_out,
				   &crit_in, &crit_out, &resume_avail);

		/* Update pressure state with hysteresis */
		if (m.avail_kb < 32 * 1024 && m.swap_free_kb < 32 * 1024) {
			lvl = LVL_EMERGENCY;
			emerg_streak++;
			crit_streak++;
			ok_streak = 0;
		} else if (m.avail_kb < crit_in ||
			   (lvl >= LVL_CRITICAL && m.avail_kb < crit_out)) {
			lvl = LVL_CRITICAL;
			emerg_streak = 0;
			crit_streak++;
			ok_streak = 0;
		} else if (m.avail_kb < elev_in ||
			   (lvl == LVL_ELEVATED && m.avail_kb < elev_out)) {
			lvl = LVL_ELEVATED;
			emerg_streak = 0;
			crit_streak = 0;
			ok_streak = 0;
		} else {
			lvl = LVL_CALM;
			emerg_streak = 0;
			crit_streak = 0;
			if (m.avail_kb >= resume_avail)
				ok_streak++;
			else
				ok_streak = 0;
		}

		int watchdog_enabled = (access(WATCHDOG_OFF_FILE, F_OK) != 0);
		int freeze_idle = (access(FREEZE_IDLE_FILE, F_OK) == 0);
		int blanked = is_screen_blanked();
		int force_waybar = 0;

		if (freeze_idle) {
			if (blanked) {
				blank_ticks++;
				if (blank_ticks == 1) {
					int n = freeze_all_for_blank(focused_app);
					if (n > 0)
						fprintf(stderr,
							"p105-taskmgr: screen blanked -> froze %d app(s)\n",
							n);
				}
				was_blanked = 1;
			} else {
				if (was_blanked) {
					int n = thaw_by_reason(FREEZE_BLANKED);
					if (n > 0)
						fprintf(stderr,
							"p105-taskmgr: screen unblanked -> resumed %d process(es)\n",
							n);
					was_blanked = 0;
					blank_ticks = 0;
					force_waybar = 1;
				}
				if (ftm_bound)
					freeze_minimized_apps(tls, focused_app, now);
			}
		} else {
			if (was_blanked) {
				thaw_by_reason(FREEZE_BLANKED);
				was_blanked = 0;
				force_waybar = 1;
			}
			blank_ticks = 0;
		}

		struct paused_entry paused[MAX_PAUSED];
		int npaused = load_paused(paused, MAX_PAUSED);

		if (watchdog_enabled && emerg_streak >= CRIT_TICKS_NEEDED) {
			static struct proc_info procs[MAX_PROCS];
			int nprocs = scan_procs(procs, MAX_PROCS, focused_app,
						paused, npaused);
			pid_t vic = pick_heaviest_victim(procs, nprocs, 1,
							 MIN_FREEZE_RSS_KB);
			if (vic > 0) {
				int idx = find_proc_idx(procs, nprocs, vic);
				fprintf(stderr,
					"p105-taskmgr: EMERGENCY (avail=%ldM swapfree=%ldM) killing %s (pid %d)\n",
					m.avail_kb / 1024, m.swap_free_kb / 1024,
					idx >= 0 ? procs[idx].comm : "?", (int)vic);
				kill_family(vic);
				emerg_streak = 0;
				crit_streak = 0;
				npaused = load_paused(paused, MAX_PAUSED);
			}
		} else if (watchdog_enabled && crit_streak >= CRIT_TICKS_NEEDED) {
			static struct proc_info procs[MAX_PROCS];
			int nprocs = scan_procs(procs, MAX_PROCS, focused_app,
						paused, npaused);
			pid_t vic = pick_heaviest_victim(procs, nprocs, 0,
							 MIN_FREEZE_RSS_KB);
			if (vic > 0) {
				int idx = find_proc_idx(procs, nprocs, vic);
				fprintf(stderr,
					"p105-taskmgr: CRITICAL (avail=%ldM) auto-freezing %s (pid %d, rss=%ldM)\n",
					m.avail_kb / 1024,
					idx >= 0 ? procs[idx].comm : "?",
					(int)vic,
					idx >= 0 ? procs[idx].rss_kb / 1024 : 0);
				freeze_family(vic, FREEZE_PRESSURE);
				crit_streak = 0;
				npaused = load_paused(paused, MAX_PAUSED);
			}
		} else if (watchdog_enabled && ok_streak >= RESUME_TICKS_OK && npaused > 0) {
			if (resume_one_pressure_family(focused_app, m.avail_kb) > 0) {
				ok_streak = 0;
				npaused = load_paused(paused, MAX_PAUSED);
			}
		}

		/* Only notify Waybar when the rendered status changed and screen is awake */
		char json[384];
		format_waybar_json(&m, lvl, npaused, json, sizeof(json));
		if (force_waybar || strcmp(json, last_json) != 0) {
			write_atomic(STATE_FILE, json, strlen(json));
			snprintf(last_json, sizeof(last_json), "%s", json);
			if (!blanked)
				signal_waybar_if_awake();
		}
	}

	fprintf(stderr, "p105-taskmgr: exiting, resuming auto-frozen apps\n");
	thaw_all_paused(1);
	if (wl_fd >= 0)
		close(wl_fd);
	/* Keep the pid file (same inode for the next daemon's flock); empty it */
	if (ftruncate(lock_fd, 0) < 0)
		fprintf(stderr, "p105-taskmgr: warning: cannot clear %s\n", PID_FILE);
	close(lock_fd);
	return 0;
}

/* ---- CLI subcommands ----------------------------------------------------- */

struct app_row {
	pid_t pid;
	long rss_kb;
	int paused;
	int auto_paused;
	int focused;
	char comm[32];
};

static int cmp_app_row(const void *a, const void *b)
{
	const struct app_row *ra = a, *rb = b;
	/* Show paused apps first, then sort by RSS descending */
	if (ra->paused != rb->paused)
		return rb->paused - ra->paused;
	if (rb->rss_kb > ra->rss_kb)
		return 1;
	if (rb->rss_kb < ra->rss_kb)
		return -1;
	return strcmp(ra->comm, rb->comm);
}

static int cmd_list(void)
{
	static struct proc_info procs[MAX_PROCS];
	static struct paused_entry paused[MAX_PAUSED];
	static struct app_row rows[MAX_PROCS];
	char focused[128];
	int npaused, nprocs, nrows = 0;

	read_focused_file(focused, sizeof(focused));
	npaused = load_paused(paused, MAX_PAUSED);
	nprocs = scan_procs(procs, MAX_PROCS, focused, paused, npaused);

	for (int i = 0; i < nprocs; i++) {
		const struct proc_info *p = &procs[i];
		if (p->is_protected)
			continue;
		/* Group under top-most non-protected ancestor */
		int pi = find_proc_idx(procs, nprocs, p->ppid);
		if (pi >= 0 && !procs[pi].is_protected)
			continue;

		int fam[64];
		int nf = collect_family(procs, nprocs, p->pid, fam, 64);
		long fam_rss = 0;
		int any_paused = 0, any_auto = 0, any_focused = 0;
		for (int k = 0; k < nf; k++) {
			fam_rss += procs[fam[k]].rss_kb;
			if (procs[fam[k]].is_paused)
				any_paused = 1;
			if (procs[fam[k]].is_auto_paused > any_auto)
				any_auto = procs[fam[k]].is_auto_paused;
			if (procs[fam[k]].is_focused)
				any_focused = 1;
		}
		rows[nrows].pid = p->pid;
		rows[nrows].rss_kb = fam_rss;
		rows[nrows].paused = any_paused;
		rows[nrows].auto_paused = any_auto;
		rows[nrows].focused = any_focused;
		snprintf(rows[nrows].comm, sizeof(rows[nrows].comm), "%s", p->comm);
		nrows++;
	}

	qsort(rows, (size_t)nrows, sizeof(rows[0]), cmp_app_row);

	for (int i = 0; i < nrows; i++) {
		const char *st = rows[i].paused
			? (rows[i].auto_paused == FREEZE_PRESSURE ? "AUTO"
			   : (rows[i].auto_paused >= FREEZE_MINIMIZED ? "IDLE" : "PAUSED"))
			: (rows[i].focused ? "ACTIVE" : "RUN");
		printf("%d\t%s\t%ld\t%s\n",
		       (int)rows[i].pid, st,
		       (rows[i].rss_kb + 512) / 1024, rows[i].comm);
	}
	return 0;
}

static int cmd_status(void)
{
	int fd = open(STATE_FILE, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		char buf[512];
		ssize_t n = read(fd, buf, sizeof(buf) - 1);
		close(fd);
		if (n > 0) {
			buf[n] = '\0';
			fputs(buf, stdout);
			return 0;
		}
	}
	struct mem_info m;
	struct paused_entry paused[MAX_PAUSED];
	char json[384];
	int npaused = load_paused(paused, MAX_PAUSED);
	if (read_mem_info(&m) < 0)
		return 1;
	format_waybar_json(&m, LVL_CALM, npaused, json, sizeof(json));
	fputs(json, stdout);
	return 0;
}

static int cmd_pause_bg(void)
{
	static struct proc_info procs[MAX_PROCS];
	static struct paused_entry paused[MAX_PAUSED];
	char focused[128];
	int npaused, nprocs, count = 0;

	read_focused_file(focused, sizeof(focused));
	npaused = load_paused(paused, MAX_PAUSED);
	nprocs = scan_procs(procs, MAX_PROCS, focused, paused, npaused);

	for (int i = 0; i < nprocs; i++) {
		const struct proc_info *p = &procs[i];
		if (p->is_protected || p->is_focused || p->is_paused)
			continue;
		if (!is_gui_session_app(procs, nprocs, i))
			continue;
		int pi = find_proc_idx(procs, nprocs, p->ppid);
		if (pi >= 0 && !procs[pi].is_protected)
			continue;
		int fam[64];
		int nf = collect_family(procs, nprocs, p->pid, fam, 64);
		if (nf == 0 || family_has_focused(procs, fam, nf))
			continue;
		if (freeze_family(p->pid, 0) > 0)
			count++;
	}
	refresh_waybar_state(LVL_CALM);
	printf("paused %d background app(s)\n", count);
	return 0;
}

static void usage(void)
{
	fprintf(stderr,
		"usage: p105-taskmgr <daemon|status|list|pause PID|resume PID|"
		"pause-bg|resume-all|kill PID|watchdog [on|off]|freeze-idle [on|off]>\n");
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		usage();
		return 1;
	}
	if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0 ||
	    strcmp(argv[1], "help") == 0) {
		usage();
		return 0;
	}

	if (strcmp(argv[1], "daemon") == 0)
		return cmd_daemon();
	if (strcmp(argv[1], "status") == 0)
		return cmd_status();
	if (strcmp(argv[1], "list") == 0)
		return cmd_list();
	if (strcmp(argv[1], "pause-bg") == 0)
		return cmd_pause_bg();
	if (strcmp(argv[1], "resume-all") == 0) {
		int n = thaw_all_paused(0);
		refresh_waybar_state(LVL_CALM);
		printf("resumed %d process(es)\n", n);
		return 0;
	}
	if (strcmp(argv[1], "pause") == 0 && argc == 3) {
		pid_t pid = (pid_t)atoi(argv[2]);
		if (freeze_family(pid, 0) < 0) {
			fprintf(stderr, "p105-taskmgr: cannot pause pid %d\n", (int)pid);
			return 1;
		}
		refresh_waybar_state(LVL_CALM);
		return 0;
	}
	if (strcmp(argv[1], "resume") == 0 && argc == 3) {
		pid_t pid = (pid_t)atoi(argv[2]);
		thaw_family(pid);
		refresh_waybar_state(LVL_CALM);
		return 0;
	}
	if (strcmp(argv[1], "kill") == 0 && argc == 3) {
		pid_t pid = (pid_t)atoi(argv[2]);
		if (kill_family(pid) < 0) {
			fprintf(stderr, "p105-taskmgr: cannot kill pid %d\n", (int)pid);
			return 1;
		}
		refresh_waybar_state(LVL_CALM);
		return 0;
	}
	if (strcmp(argv[1], "watchdog") == 0) {
		ensure_run_dir();
		if (argc == 3 && strcmp(argv[2], "off") == 0) {
			write_atomic(WATCHDOG_OFF_FILE, "1\n", 2);
		} else if (argc == 3 && strcmp(argv[2], "on") == 0) {
			unlink(WATCHDOG_OFF_FILE);
		}
		printf("%s\n", access(WATCHDOG_OFF_FILE, F_OK) == 0 ? "off" : "on");
		return 0;
	}
	if (strcmp(argv[1], "freeze-idle") == 0) {
		ensure_run_dir();
		if (argc == 3 && strcmp(argv[2], "on") == 0) {
			write_atomic(FREEZE_IDLE_FILE, "1\n", 2);
		} else if (argc == 3 && strcmp(argv[2], "off") == 0) {
			unlink(FREEZE_IDLE_FILE);
			thaw_by_reason(FREEZE_MINIMIZED);
			thaw_by_reason(FREEZE_BLANKED);
			refresh_waybar_state(LVL_CALM);
		}
		printf("%s\n", access(FREEZE_IDLE_FILE, F_OK) == 0 ? "on" : "off");
		return 0;
	}

	usage();
	return 1;
}
