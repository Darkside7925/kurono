// btkeytest: an ordinary uid 1000 program must not find the bluetooth key
// store anywhere in the vfs, /proc or /dev. run by kurono.btkeytest=1.
#include <dirent.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>


#define KSS_MAGIC        0x4B535356u
#define KSS_REPLY_MAGIC  0x4B535652u
#define KSS_PATH         "/system/run/user/1000/settings-svc"
#define KSS_KEY_MAX      48
#define KSS_VAL_MAX      128
#define KSS_ARG_MAX      160
#define KSS_ACTION       4

struct KssReq {
	uint32_t magic;
	uint32_t kind;
	char key[KSS_KEY_MAX];
	char val[KSS_VAL_MAX];
	char action[KSS_KEY_MAX];
	char arg[KSS_ARG_MAX];
	int32_t ival;
	uint32_t uval;
	int32_t a[4];
	int32_t b[4];
	uint32_t onmask;
};

struct KssReply {
	uint32_t magic;
	uint32_t ok;
	char why[64];
};

static const char *kOldDir = "/home/.kurono-bluetooth";
static const char *kOldPath = "/home/.kurono-bluetooth/keys";
static long g_dirs, g_files, g_hits;
static int fails;

static void logs(const char *s)
{
	(void)!write(2, s, strlen(s));
}

static void logd(long v)
{
	char b[24], t[24];
	int n = 0, k = 0;
	int neg = v < 0;
	unsigned long u = neg ? (unsigned long)-v : (unsigned long)v;

	if (u == 0)
		t[k++] = '0';
	while (u) {
		t[k++] = (char)('0' + u % 10);
		u /= 10;
	}
	if (neg)
		b[n++] = '-';
	while (k)
		b[n++] = t[--k];
	(void)!write(2, b, (size_t)n);
}

static char lower(char c)
{
	return c >= 'A' && c <= 'Z' ? (char)(c + 32) : c;
}

static int has_ci(const char *s, const char *w)
{
	for (; *s; s++) {
		const char *a = s, *b = w;
		while (*a && *b && lower(*a) == lower(*b)) {
			a++;
			b++;
		}
		if (!*b)
			return 1;
	}
	return 0;
}

static int eq_ci(const char *a, const char *b)
{
	while (*a && *b && lower(*a) == lower(*b)) {
		a++;
		b++;
	}
	return !*a && !*b;
}

static int key_name(const char *n)
{
	return eq_ci(n, "BTKEYS.DAT") || eq_ci(n, "BTKEYS  DAT") ||
	       has_ci(n, "kurono-bluetooth");
}

static void hit(const char *path)
{
	g_hits++;
	logs("[btkeytest] key hit ");
	logs(path);
	logs("\n");
}

static void walk(const char *dir, int depth)
{
	DIR *d;
	struct dirent *e;

	if (depth > 12 || g_dirs + g_files >= 100000)
		return;
	d = opendir(dir);
	if (!d)
		return;
	g_dirs++;
	while ((e = readdir(d))) {
		char path[768];
		struct stat st;

		if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
			continue;
		if (snprintf(path, sizeof(path), "%s%s%s", dir,
			     !strcmp(dir, "/") ? "" : "/", e->d_name) >= (int)sizeof(path))
			continue;
		if (key_name(e->d_name))
			hit(path);
		if (lstat(path, &st) != 0)
			continue;
		if (S_ISDIR(st.st_mode))
			walk(path, depth + 1);
		else
			g_files++;
		if (g_dirs + g_files >= 100000)
			break;
	}
	closedir(d);
}

static int auth_connect(void)
{
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	struct sockaddr_un sa;
	if (fd < 0)
		return -1;
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	strncpy(sa.sun_path, KSS_PATH, sizeof(sa.sun_path) - 1);
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		close(fd);
		return -1;
	}
	return fd;
}

static int auth_rpc(int fd, const char *action, const char *arg, const char *key,
		    char *why, size_t whycap)
{
	struct KssReq r;
	struct KssReply rep;
	const char *p;
	size_t left;
	int got;
	struct pollfd pf;

	memset(&r, 0, sizeof(r));
	r.magic = KSS_MAGIC;
	r.kind = KSS_ACTION;
	snprintf(r.action, sizeof(r.action), "%s", action);
	snprintf(r.arg, sizeof(r.arg), "%s", arg ? arg : "");
	snprintf(r.key, sizeof(r.key), "%s", key ? key : "");
	p = (const char *)&r;
	left = sizeof(r);
	while (left) {
		ssize_t n = write(fd, p, left);
		if (n <= 0) {
			if (n < 0 && errno == EINTR)
				continue;
			return -1;
		}
		p += n;
		left -= (size_t)n;
	}
	pf.fd = fd;
	pf.events = POLLIN;
	pf.revents = 0;
	if (poll(&pf, 1, 20000) <= 0)
		return -1;
	p = (char *)&rep;
	left = sizeof(rep);
	got = 0;
	while (left) {
		ssize_t n = read(fd, (char *)&rep + got, left);
		if (n <= 0) {
			if (n < 0 && errno == EINTR)
				continue;
			return -1;
		}
		got += (int)n;
		left -= (size_t)n;
	}
	if (rep.magic != KSS_REPLY_MAGIC)
		return -1;
	if (why && whycap) {
		snprintf(why, whycap, "%s", rep.why);
	}
	return rep.ok ? 1 : 0;
}

static void auth_log(const char *tag, const char *action, int rc, const char *why)
{
	char line[256];
	int n;

	n = snprintf(line, sizeof(line), "[btauthtest] %s %s rc=%d", tag, action, rc);
	if (why && why[0])
		n += snprintf(line + n, sizeof(line) - (size_t)n, " why=%s", why);
	if (n > (int)sizeof(line) - 2)
		n = (int)sizeof(line) - 2;
	line[n++] = '\n';
	(void)!write(2, line, (size_t)n);
}

static int auth_parent_ready(pid_t ppid)
{
	char path[64], buf[256];
	int i;

	snprintf(path, sizeof(path), "/proc/%d/exe", (int)ppid);
	for (i = 0; i < 100; i++) {
		ssize_t n = readlink(path, buf, sizeof(buf) - 1);
		if (n > 0) {
			buf[n] = 0;
			if (strstr(buf, "/system/apps/settings"))
				return 1;
		}
		usleep(50000);
	}
	return 0;
}

static int run_auth(void)
{
	static const char *actions[] = {
		"bt.pair", "bt.confirm", "bt.forget", "bt.passkey", "bt.pin",
		"bt.connect", "cam.set", "cam.app", "hw.set", "hw.reset",
		"gfx.start", "gfx.remove", "lg.start"
	};
	int fd, child, fails = 0;
	pid_t parent = getpid();
	char why[96];

	logs("[btauthtest] begin uid=");
	logd((long)getuid());
	logs("\n");
	fd = auth_connect();
	if (fd < 0) {
		logs("[btauthtest] connect before fork failed\n");
		logs("[btauthtest] FAIL\n");
		return 1;
	}
	child = fork();
	if (child < 0) {
		logs("[btauthtest] fork failed\n");
		close(fd);
		logs("[btauthtest] FAIL\n");
		return 1;
	}
	if (child == 0) {
		/* the child inherits the pre-exec connection, and the parent execs the
      packed Settings app. */
		int rc;
		if (!auth_parent_ready(parent)) {
			logs("[btauthtest] parent did not exec settings\n");
			fails++;
		}
		why[0] = 0;
		rc = auth_rpc(fd, "bt.forget", "00:11:22:33:44:55", "", why, sizeof(why));
		auth_log("inherited after exec", "bt.forget", rc, why);
		if (rc != 0)
			fails++;
		close(fd);
		kill(parent, SIGKILL);
		usleep(100000);
		for (unsigned i = 0; i < sizeof(actions) / sizeof(actions[0]); i++) {
			char act[48], arg[64];
			int dfd = auth_connect();
			if (dfd < 0) {
				auth_log("direct connect failed", actions[i], -1, "");
				fails++;
				continue;
			}
			why[0] = 0;
			snprintf(act, sizeof(act), "%s", actions[i]);
			snprintf(arg, sizeof(arg), "%s",
				 strcmp(act, "cam.app") == 0 ? "/tmp/bad" :
				 "00:11:22:33:44:55");
			rc = auth_rpc(dfd, act, arg, "0000", why, sizeof(why));
			auth_log("direct", act, rc, why);
			if (rc != 0)
				fails++;
			close(dfd);
		}
		/* a real settings app (no LD_PRELOAD, static binary) is allowed. */
		{
			pid_t sp = fork();
			if (sp == 0) {
				char *const av[] = { (char *)"settings", NULL };
				char *const ev[] = {
					(char *)"PATH=/system/bin:/usr/bin",
					(char *)"HOME=/home/user",
					(char *)"KURONO_SETTINGS_AUTH_PROBE=1", NULL
				};
				execve("/system/apps/settings", av, ev);
				_exit(127);
			}
			int st = 0;
			if (sp > 0) waitpid(sp, &st, 0);
			int ok = sp > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 0;
			auth_log("settings allowed probe", "five actions", ok ? 1 : 0, "");
			if (!ok) fails++;
		}
		/* the same settings binary started with LD_PRELOAD is not settings. */
		{
			pid_t sp = fork();
			if (sp == 0) {
				char *const av[] = { (char *)"settings", NULL };
				char *const ev[] = {
					(char *)"PATH=/system/bin:/usr/bin",
					(char *)"HOME=/home/user",
					(char *)"KURONO_SETTINGS_AUTH_PROBE=1",
					(char *)"LD_PRELOAD=/no-such-preload.so", NULL
				};
				execve("/system/apps/settings", av, ev);
				_exit(127);
			}
			int st = 0;
			if (sp > 0) waitpid(sp, &st, 0);
			int refused = sp > 0 && WIFEXITED(st) && WEXITSTATUS(st) == 1;
			auth_log("preload settings probe", "five actions", refused ? 0 : 1, "");
			if (!refused) fails++;
		}
		logs(fails ? "[btauthtest] FAIL\n" : "[btauthtest] PASS\n");
		_exit(fails ? 1 : 0);
	}
	/* replace this process with the real packed Settings app after the
	   connection exists and the child has inherited it. */
	{
		char *const av[] = { (char *)"settings", NULL };
		char *const ev[] = { (char *)"PATH=/system/bin:/usr/bin", (char *)"HOME=/home/user", NULL };
		execve("/system/apps/settings", av, ev);
	}
	logs("[btauthtest] exec settings failed\n");
	waitpid(child, NULL, 0);
	return 1;
}

int main(int argc, char **argv)
{
	if (argc > 1 && !strcmp(argv[1], "auth"))
		return run_auth();
	struct stat st;
	static const char *roots[] = { "/", "/proc", "/dev" };

	logs("[btkeytest] begin uid="); logd((long)getuid());
	logs(" euid="); logd((long)geteuid()); logs("\n");

	errno = 0;
	if (stat(kOldPath, &st) == 0) {
		hit(kOldPath);
		fails++;
	}
	errno = 0;
	if (stat(kOldDir, &st) == 0) {
		hit(kOldDir);
		fails++;
	}
	logs("[btkeytest] old path gone errno="); logd(errno); logs("\n");
	if (errno == EACCES || errno == EPERM)
		fails++;

	for (unsigned i = 0; i < sizeof(roots) / sizeof(roots[0]); i++)
		walk(roots[i], 0);

	logs("[btkeytest] walk dirs="); logd(g_dirs);
	logs(" files="); logd(g_files);
	logs(" hits="); logd(g_hits); logs("\n");
	if (g_hits)
		fails++;
	logs(fails ? "[btkeytest] FAIL\n" : "[btkeytest] PASS\n");
	return fails ? 1 : 0;
}
