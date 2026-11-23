/*
 * Copyright (C) 2013-2023 Nikos Mavrogiannopoulos
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <config.h>
#include <syslog.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <netdb.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <arpa/inet.h>
#include <base64-helper.h>

#include <worker.h>
#include <main.h>
#include "sec-mod.h"
#include "log.h"

/* This global variable is used by oc_syslog() */
int global_log_prio = DEFAULT_LOG_LEVEL;

void __attribute__ ((format(printf, 2, 3)))
    oc_syslog(int priority, const char *fmt, ...)
{
	char buf[512];
	va_list args;
	int syslog_prio;

	if (!log_check_priority(priority, global_log_prio, &syslog_prio))
		return;

	va_start(args, fmt);
	vsnprintf(buf, sizeof(buf), fmt, args);
	va_end(args);

	_oc_syslog(syslog_prio, "%s", buf);
}

/* ---- Log files ('log-dir') --------------------------------------------
 *
 * Every log message that goes to syslog/stderr is also appended to the
 * active file <log-dir>/ocserv.log. At local midnight the main process
 * renames it to ocserv-YYYY-MM-DD.log, the day its content belongs to, and
 * starts a new ocserv.log; older days therefore stay in place as the
 * archive.
 *
 * All the processes (main, sec-mod, workers) append with O_APPEND, which
 * keeps each line intact. Only the main process renames: the sandboxed
 * workers are not allowed to. The others notice that the file was replaced
 * (the path no longer leads to the file they hold) and reopen ocserv.log,
 * which also makes a manual mv or an external logrotate work.
 *
 * The main process also deletes the archives older than 'log-retain-days'.
 */
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>

#define LOGFILE_ACTIVE "ocserv.log"
#define LOGFILE_PREFIX "ocserv-"
#define LOGFILE_SUFFIX ".log"

static struct {
	int enabled;
	int fd;
	dev_t dev; /* identity of the file behind fd */
	ino_t ino;
	int day_key; /* YYYYMMDD at the last rotation check (main only) */
	char dir[PATH_MAX - 64];
	uid_t uid;
	gid_t gid;
	unsigned int retain_days;
	pid_t rotator_pid; /* the process that renames and prunes */
	time_t retry_after;
} file_log = { .fd = -1 };

static int day_key_of(const struct tm *tm)
{
	return (tm->tm_year + 1900) * 10000 + (tm->tm_mon + 1) * 100 +
	       tm->tm_mday;
}

static void active_path(char *buf, size_t len)
{
	snprintf(buf, len, "%s/" LOGFILE_ACTIVE, file_log.dir);
}

/* @n > 0 adds a counter, for a day that already has an archive */
static void archive_path(char *buf, size_t len, const struct tm *tm,
			 unsigned int n)
{
	if (n == 0)
		snprintf(buf, len,
			 "%s/" LOGFILE_PREFIX "%04d-%02d-%02d" LOGFILE_SUFFIX,
			 file_log.dir, tm->tm_year + 1900, tm->tm_mon + 1,
			 tm->tm_mday);
	else
		snprintf(buf, len,
			 "%s/" LOGFILE_PREFIX "%04d-%02d-%02d.%u" LOGFILE_SUFFIX,
			 file_log.dir, tm->tm_year + 1900, tm->tm_mon + 1,
			 tm->tm_mday, n);
}

static int open_active(void)
{
	char path[PATH_MAX];
	struct stat st;
	int fd;

	active_path(path, sizeof(path));
	fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_CLOEXEC, 0640);
	if (fd < 0)
		return -1;

	/* A root process creating the file must hand it over to the
	 * unprivileged user the other processes run as. */
	if (geteuid() == 0 && file_log.uid != (uid_t)-1) {
		if (fchown(fd, file_log.uid, file_log.gid) < 0) {
			/* not fatal */
		}
	}

	if (fstat(fd, &st) == 0) {
		file_log.dev = st.st_dev;
		file_log.ino = st.st_ino;
	}
	return fd;
}

static void reopen_active(time_t now)
{
	int nfd = open_active();

	if (nfd >= 0) {
		if (file_log.fd >= 0)
			close(file_log.fd);
		file_log.fd = nfd;
	} else {
		/* e.g. a chrooted worker that cannot reach the directory
		 * any more: keep using the file we have */
		file_log.retry_after = now + 30;
	}
}

/* Renames ocserv.log to ocserv-<day>.log, for the day (YYYYMMDD) its content
 * belongs to. Returns 1 if it was archived (the name is in @to), 0 if there
 * was nothing to archive, -1 on failure (errno in @err, name tried in @to). */
static int archive_active(int day_key, char *to, size_t tolen, int *err)
{
	char from[PATH_MAX];
	struct stat st, t;
	struct tm tm;
	unsigned int n;

	active_path(from, sizeof(from));
	if (stat(from, &st) != 0 || st.st_size == 0)
		return 0;

	memset(&tm, 0, sizeof(tm));
	tm.tm_year = day_key / 10000 - 1900;
	tm.tm_mon = (day_key / 100) % 100 - 1;
	tm.tm_mday = day_key % 100;

	for (n = 0; n < 100; n++) {
		archive_path(to, tolen, &tm, n);
		if (lstat(to, &t) != 0 && errno == ENOENT) {
			if (rename(from, to) < 0) {
				*err = errno;
				return -1;
			}
			return 1;
		}
	}
	*err = EEXIST;
	return -1;
}

/* At start-up: a file left over from an earlier day (e.g. the server was
 * down at midnight) is named after its last modification. */
static int archive_stale_active(int today_key, char *to, size_t tolen,
				int *err)
{
	char from[PATH_MAX];
	struct stat st;
	struct tm ft;

	active_path(from, sizeof(from));
	if (stat(from, &st) != 0 || st.st_size == 0)
		return 0;
	if (localtime_r(&st.st_mtime, &ft) == NULL ||
	    day_key_of(&ft) >= today_key)
		return 0;

	return archive_active(day_key_of(&ft), to, tolen, err);
}

/* Says what happened, so that a rotation that does not work is not silent */
static void report_archive(int r, const char *to, int err)
{
	if (r > 0)
		oc_syslog(LOG_INFO, "log file archived as %s", to);
	else if (r < 0)
		oc_syslog(LOG_WARNING, "cannot archive the log file as %s: %s",
			  to, strerror(err));
}

/* Removes ocserv-YYYY-MM-DD[.N].log[.gz] older than retain_days. */
static void prune_old_files(time_t now)
{
	struct tm tm;
	struct dirent *e;
	DIR *d;
	time_t cutoff;
	int cutoff_key;

	if (file_log.retain_days == 0)
		return;

	cutoff = now - (time_t)file_log.retain_days * 86400;
	if (localtime_r(&cutoff, &tm) == NULL)
		return;
	cutoff_key = day_key_of(&tm);

	d = opendir(file_log.dir);
	if (d == NULL)
		return;

	while ((e = readdir(d)) != NULL) {
		int y, m, dd, n = 0;
		const char *rest;

		if (strncmp(e->d_name, LOGFILE_PREFIX,
			    sizeof(LOGFILE_PREFIX) - 1) != 0)
			continue;
		if (sscanf(e->d_name + sizeof(LOGFILE_PREFIX) - 1,
			   "%4d-%2d-%2d%n", &y, &m, &dd, &n) != 3 ||
		    n != 10)
			continue;
		rest = e->d_name + sizeof(LOGFILE_PREFIX) - 1 + n;
		if (rest[0] == '.' && isdigit((unsigned char)rest[1])) {
			rest++;
			while (isdigit((unsigned char)*rest))
				rest++;
		}
		if (strcmp(rest, LOGFILE_SUFFIX) != 0 &&
		    strcmp(rest, LOGFILE_SUFFIX ".gz") != 0)
			continue;

		if (y * 10000 + m * 100 + dd < cutoff_key)
			unlinkat(dirfd(d), e->d_name, 0);
	}
	closedir(d);
}

void oc_file_log_setup(const char *dir, uid_t uid, gid_t gid,
		       unsigned int retain_days, unsigned int is_main)
{
	time_t now;
	struct tm tm;
	char arch_to[PATH_MAX];
	int arch = 0, arch_err = 0;

	if (dir == NULL || dir[0] == 0 || strlen(dir) >= sizeof(file_log.dir))
		return;

	snprintf(file_log.dir, sizeof(file_log.dir), "%s", dir);
	file_log.uid = uid;
	file_log.gid = gid;
	file_log.retain_days = retain_days;

	/* Load the time zone now: workers may chroot() later, where
	 * /etc/localtime is not reachable, and would otherwise switch to
	 * UTC. */
	tzset();

	if (is_main) {
		/* Only a directory we create is handed over; an existing
		 * directory is the administrator's business. */
		if (mkdir(file_log.dir, 0750) == 0 && geteuid() == 0 &&
		    uid != (uid_t)-1) {
			if (chown(file_log.dir, uid, gid) < 0) {
				/* not fatal */
			}
		}
	}

	now = time(NULL);
	if (localtime_r(&now, &tm) == NULL)
		return;
	file_log.day_key = day_key_of(&tm);

	/* a file left over from an earlier day (e.g. the server was down
	 * at midnight) is archived before we start appending */
	if (is_main)
		arch = archive_stale_active(file_log.day_key, arch_to,
					    sizeof(arch_to), &arch_err);

	file_log.fd = open_active();
	if (file_log.fd < 0) {
		if (is_main)
			fprintf(stderr,
				"ocserv: cannot open log file in '%s': %s\n",
				file_log.dir, strerror(errno));
		file_log.retry_after = now + 30;
	}
	file_log.enabled = 1;

	if (is_main) {
		report_archive(arch, arch_to, arch_err);
		prune_old_files(now);
	}
}

/* To be called by the main process, once it has its final pid (after
 * daemon()): from now on only this process renames and prunes. */
void oc_file_log_set_rotator(void)
{
	if (file_log.enabled)
		file_log.rotator_pid = getpid();
}

/* Starts the new day: archive the active file and begin a new one. */
void oc_file_log_rotate(void)
{
	struct tm tm;
	time_t now;
	char arch_to[PATH_MAX];
	int key, prev, arch = 0, arch_err = 0;

	if (!file_log.enabled || file_log.rotator_pid != getpid())
		return;

	now = time(NULL);
	if (localtime_r(&now, &tm) == NULL)
		return;
	key = day_key_of(&tm);
	if (key == file_log.day_key && file_log.fd >= 0)
		return;

	/* The active file holds the day that is ending: archive it under
	 * that day, whatever its modification time says (another process may
	 * have written to it right after midnight). */
	prev = file_log.day_key;
	file_log.day_key = key;
	if (prev != key)
		arch = archive_active(prev, arch_to, sizeof(arch_to),
				      &arch_err);
	reopen_active(now);
	report_archive(arch, arch_to, arch_err);
	prune_old_files(now);
}

static const char *prio_name(int priority)
{
	switch (priority & 7) {
	case LOG_EMERG:
	case LOG_ALERT:
	case LOG_CRIT:
	case LOG_ERR:
		return "ERROR";
	case LOG_WARNING:
		return "WARN";
	case LOG_NOTICE:
		return "NOTICE";
	case LOG_INFO:
		return "INFO";
	default:
		return "DEBUG";
	}
}

void oc_file_log_write(int priority, const char *msg)
{
	char line[1100];
	char path[PATH_MAX];
	struct stat st;
	struct tm tm;
	time_t now;
	size_t len, i;
	int n;

	if (!file_log.enabled)
		return;

	now = time(NULL);
	if (localtime_r(&now, &tm) == NULL)
		return;

	/* the main process starts the new day even if its timer is late */
	if (file_log.rotator_pid == getpid() &&
	    day_key_of(&tm) != file_log.day_key)
		oc_file_log_rotate();

	/* Follow the file if it was renamed or replaced by someone else. */
	if (now >= file_log.retry_after) {
		active_path(path, sizeof(path));
		if (file_log.fd < 0) {
			reopen_active(now);
		} else if (stat(path, &st) == 0) {
			if (st.st_ino != file_log.ino ||
			    st.st_dev != file_log.dev)
				reopen_active(now);
		} else if (errno == ENOENT) {
			reopen_active(now);
		}
	}
	if (file_log.fd < 0)
		return;

	n = snprintf(line, sizeof(line),
		     "%04d-%02d-%02d %02d:%02d:%02d %-6s ocserv[%d]: ",
		     tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
		     tm.tm_hour, tm.tm_min, tm.tm_sec, prio_name(priority),
		     (int)getpid());
	if (n < 0 || (size_t)n >= sizeof(line) - 2)
		return;
	len = n;

	/* one record per line, whatever the message contains */
	for (i = 0; msg[i] != 0 && len < sizeof(line) - 2; i++) {
		unsigned char c = (unsigned char)msg[i];

		line[len++] = ((c < 0x20 && c != '\t') || c == 0x7f) ? '?' :
								       (char)c;
	}
	line[len++] = '\n';

	while (write(file_log.fd, line, len) < 0 && errno == EINTR)
		;
}

/* Used through the _oc_syslog() macro: formats and appends to the file. */
void __attribute__((format(printf, 2, 3)))
oc_file_log_fmt(int priority, const char *fmt, ...)
{
	char buf[1024];
	va_list args;

	if (!file_log.enabled)
		return;

	va_start(args, fmt);
	vsnprintf(buf, sizeof(buf), fmt, args);
	va_end(args);

	oc_file_log_write(priority, buf);
}
