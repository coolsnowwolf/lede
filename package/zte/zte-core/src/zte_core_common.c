// SPDX-License-Identifier: GPL-2.0-only
#define _DEFAULT_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "zte_core.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static zc_npu_ioctl_fn g_mock_ioctl;
static char g_root_prefix[256];

void zc_set_npu_ioctl_mock(zc_npu_ioctl_fn fn)
{
	g_mock_ioctl = fn;
}

void zc_set_root_prefix(const char *prefix)
{
	if (!prefix || !*prefix) {
		g_root_prefix[0] = '\0';
		return;
	}
	snprintf(g_root_prefix, sizeof(g_root_prefix), "%s", prefix);
	size_t n = strlen(g_root_prefix);
	while (n > 1 && g_root_prefix[n - 1] == '/')
		g_root_prefix[--n] = '\0';
}

const char *zc_root_prefix(void)
{
	if (g_root_prefix[0])
		return g_root_prefix;
#ifdef ZTE_CORE_UNIT_TEST
	const char *env = getenv("ZTE_CORE_MOCK_ROOT");
	if (env && *env)
		return env;
#endif
	return "";
}

const char *zc_rel_path(const char *abs_path, char *buf, size_t buf_sz)
{
	const char *pfx = zc_root_prefix();

	if (!pfx[0] || !abs_path || abs_path[0] != '/')
		return abs_path;
	size_t pl = strlen(pfx);
	if (strncmp(abs_path, pfx, pl) == 0 &&
	    (abs_path[pl] == '/' || abs_path[pl] == '\0'))
		return abs_path;
	snprintf(buf, buf_sz, "%s%s", pfx, abs_path);
	return buf;
}

void zc_secure_zero(void *ptr, size_t len)
{
	volatile uint8_t *p = (volatile uint8_t *)ptr;

	if (!p)
		return;
	while (len--)
		*p++ = 0;
}

uint32_t zc_crc32_ieee_update(uint32_t state, const uint8_t *buf, size_t len)
{
	uint32_t crc = state;

	for (size_t i = 0; i < len; i++) {
		crc ^= (uint32_t)buf[i];
		for (int b = 0; b < 8; b++)
			crc = (crc & 1U) ? ((crc >> 1) ^ 0xedb88320U) : (crc >> 1);
	}
	return crc;
}

uint32_t zc_crc32_ieee(const uint8_t *buf, size_t len)
{
	return ~zc_crc32_ieee_update(0xffffffffU, buf, len);
}

uint64_t zc_mono_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

void zc_buf_init(struct zc_buf *b, size_t init_cap)
{
	memset(b, 0, sizeof(*b));
	if (init_cap < 128U)
		init_cap = 128U;
	b->data = malloc(init_cap);
	if (!b->data) {
		b->oom = true;
		return;
	}
	b->data[0] = '\0';
	b->cap = init_cap;
}

void zc_buf_free(struct zc_buf *b)
{
	if (!b)
		return;
	free(b->data);
	memset(b, 0, sizeof(*b));
}

void zc_buf_clear(struct zc_buf *b)
{
	if (!b || b->oom || !b->data)
		return;
	b->len = 0;
	b->data[0] = '\0';
}

static bool zc_buf_reserve(struct zc_buf *b, size_t add)
{
	size_t need;
	size_t new_cap;
	char *nb;

	if (!b || b->oom)
		return false;
	if (!b->data)
		zc_buf_init(b, add + 128U);
	if (b->oom)
		return false;

	need = b->len + add + 1U;
	if (need <= b->cap)
		return true;

	new_cap = b->cap ? b->cap : 256U;
	while (new_cap < need)
		new_cap *= 2U;

	nb = realloc(b->data, new_cap);
	if (!nb) {
		b->oom = true;
		return false;
	}
	b->data = nb;
	b->cap = new_cap;
	return true;
}

void zc_buf_putn(struct zc_buf *b, const char *s, size_t n)
{
	if (!s || !n || !zc_buf_reserve(b, n))
		return;
	memcpy(b->data + b->len, s, n);
	b->len += n;
	b->data[b->len] = '\0';
}

void zc_buf_puts(struct zc_buf *b, const char *s)
{
	if (!s)
		return;
	zc_buf_putn(b, s, strlen(s));
}

void zc_buf_printf(struct zc_buf *b, const char *fmt, ...)
{
	va_list ap, ap2;
	int n;

	if (!b || b->oom || !fmt)
		return;
	va_start(ap, fmt);
	va_copy(ap2, ap);
	n = vsnprintf(NULL, 0, fmt, ap);
	va_end(ap);
	if (n <= 0) {
		va_end(ap2);
		return;
	}
	if (!zc_buf_reserve(b, (size_t)n)) {
		va_end(ap2);
		return;
	}
	vsnprintf(b->data + b->len, (size_t)n + 1U, fmt, ap2);
	va_end(ap2);
	b->len += (size_t)n;
}

void zc_buf_json_str(struct zc_buf *b, const char *s)
{
	if (!s) {
		zc_buf_puts(b, "\"\"");
		return;
	}
	zc_buf_putn(b, "\"", 1);
	for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
		unsigned char c = *p;

		if (c == '"' || c == '\\') {
			char esc[2] = { '\\', (char)c };
			zc_buf_putn(b, esc, 2);
		} else if (c == '\n') {
			zc_buf_puts(b, "\\n");
		} else if (c == '\r') {
			zc_buf_puts(b, "\\r");
		} else if (c == '\t') {
			zc_buf_puts(b, "\\t");
		} else if (c < 0x20U) {
			zc_buf_printf(b, "\\u%04x", (unsigned int)c);
		} else {
			char ch = (char)c;
			zc_buf_putn(b, &ch, 1);
		}
	}
	zc_buf_putn(b, "\"", 1);
}

int zc_npu_ctl_open(bool writable)
{
	char path_buf[320];
	const char *dev_path;

	if (g_mock_ioctl)
		return 1000;
#ifdef ZTE_CORE_UNIT_TEST
	{
		const char *dev_env = getenv("ZTE_NPU_CTL_DEV");
		if (dev_env && *dev_env) {
			int mfd = open(dev_env, (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC);
			return mfd < 0 ? -errno : mfd;
		}
	}
#endif
	dev_path = zc_rel_path(ZTE_NPU_CTL_DEV_DEFAULT, path_buf, sizeof(path_buf));
	int fd = open(dev_path, (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC);
	return fd < 0 ? -errno : fd;
}

void zc_npu_ctl_close(int fd)
{
	if (!g_mock_ioctl && fd >= 0)
		close(fd);
}

int zc_npu_ctl_ioctl(int fd, unsigned long req, void *arg)
{
	int r;

	if (g_mock_ioctl)
		return g_mock_ioctl(req, arg);
	if (fd < 0)
		return -EBADF;
	do {
		r = ioctl(fd, req, arg);
	} while (r < 0 && errno == EINTR);
	if (r < 0)
		return -errno;
	return 0;
}

int zc_npu_ctl_call(unsigned long req, void *arg, bool writable)
{
	if (g_mock_ioctl)
		return g_mock_ioctl(req, arg);

	int fd = zc_npu_ctl_open(writable);
	if (fd < 0)
		return fd;
	int rc = zc_npu_ctl_ioctl(fd, req, arg);
	zc_npu_ctl_close(fd);
	return rc;
}

int zc_npu_sqm_cmd(const char *cmd_text, size_t cmd_len)
{
	if (!cmd_text)
		return -EINVAL;
	if (cmd_len == 0)
		cmd_len = strlen(cmd_text);
	if (cmd_len == 0)
		return 0;

	/* Pre-validate that no single command line exceeds the 48 KiB ioctl chunk ceiling */
	{
		size_t line_start = 0;
		for (size_t i = 0; i < cmd_len; i++) {
			if (cmd_text[i] == '\n') {
				if ((i - line_start + 1U) > 49152U)
					return -E2BIG;
				line_start = i + 1U;
			}
		}
		if ((cmd_len - line_start) > 49152U)
			return -E2BIG;
	}

	/* Chunk multi-line command batches if > 48 KiB so each ioctl stays <= 64 KiB */
	int fd = zc_npu_ctl_open(true);
	if (fd < 0)
		return fd;

	size_t pos = 0;
	int rc = 0;
	while (pos < cmd_len) {
		size_t rem = cmd_len - pos;
		size_t chunk = rem;

		if (chunk > 49152U) {
			chunk = 49152U;
			while (chunk > 0 && cmd_text[pos + chunk - 1] != '\n')
				chunk--;
			if (chunk == 0) {
				rc = -E2BIG;
				break;
			}
		}

		struct zte_npu_sqm_cmd_req req;
		memset(&req, 0, sizeof(req));
		req.version = ZTE_NPU_CTL_VERSION;
		req.flags = 0U;
		req.len = (uint32_t)chunk;
		req.reserved = 0U;
		req.buf_ptr = (uint64_t)(uintptr_t)(cmd_text + pos);

		rc = zc_npu_ctl_ioctl(fd, ZTE_NPU_CTL_IOC_SQM_CMD, &req);
		if (rc < 0)
			break;
		pos += chunk;
	}

	zc_npu_ctl_close(fd);
	return rc;
}

/* --- Zero-fork UCI parser --- */
static char *uci_next_tok(char **cursor)
{
	char *p = *cursor;

	if (!p)
		return NULL;
	while (*p && isspace((unsigned char)*p))
		p++;
	if (!*p || *p == '#') {
		*cursor = p + strlen(p);
		return NULL;
	}

	if (*p == '\'' || *p == '"') {
		char *start = p + 1;
		char *w = start;

		while (*p && !isspace((unsigned char)*p) && *p != '#') {
			if (*p == '\'' || *p == '"') {
				char quote = *p++;

				while (*p && *p != quote) {
					if (quote == '"' && *p == '\\' && p[1])
						p++;
					*w++ = *p++;
				}
				if (*p == quote)
					p++;
			} else if (*p == '\\' && p[1]) {
				p++;
				*w++ = *p++;
			} else {
				*w++ = *p++;
			}
		}
		*w = '\0';
		*cursor = p;
		return start;
	}

	char *start = p;
	while (*p && !isspace((unsigned char)*p) && *p != '#')
		p++;
	if (*p) {
		if (*p == '#') {
			*p = '\0';
			*cursor = p;
		} else {
			*p++ = '\0';
			*cursor = p;
		}
	} else {
		*cursor = p;
	}
	return start;
}

int zc_uci_load(const char *path, struct zc_uci_doc *doc)
{
	char rel[320];
	FILE *fp;
	char line[1024];
	struct zc_uci_sec *cur_sec = NULL, **sec_tail;

	memset(doc, 0, sizeof(*doc));
	sec_tail = &doc->secs;
	fp = fopen(zc_rel_path(path, rel, sizeof(rel)), "r");
	if (!fp)
		return -errno;

	while (fgets(line, sizeof(line), fp)) {
		char *cur = line;
		char *kw = uci_next_tok(&cur);

		if (!kw)
			continue;
		if (!strcmp(kw, "config")) {
			char *stype = uci_next_tok(&cur);
			char *sname = uci_next_tok(&cur);

			if (!stype)
				continue;
			struct zc_uci_sec *sec = calloc(1, sizeof(*sec));
			if (!sec) {
				fclose(fp);
				zc_uci_free(doc);
				return -ENOMEM;
			}
			sec->type = strdup(stype);
			sec->name = strdup(sname ? sname : "");
			if (!sec->type || !sec->name) {
				free(sec->type);
				free(sec->name);
				free(sec);
				fclose(fp);
				zc_uci_free(doc);
				return -ENOMEM;
			}
			*sec_tail = sec;
			sec_tail = &sec->next;
			cur_sec = sec;
		} else if ((!strcmp(kw, "option") || !strcmp(kw, "list")) && cur_sec) {
			bool is_list = (strcmp(kw, "list") == 0);
			char *okey = uci_next_tok(&cur);
			char *oval = uci_next_tok(&cur);

			if (!okey)
				continue;
			if (!oval)
				oval = "";

			if (!is_list) {
				for (struct zc_uci_opt *it = cur_sec->opts; it; it = it->next) {
					if (!it->is_list && !strcmp(it->key, okey)) {
						char *nv = strdup(oval);
						if (!nv) {
							fclose(fp);
							zc_uci_free(doc);
							return -ENOMEM;
						}
						free(it->val);
						it->val = nv;
						okey = NULL;
						break;
					}
				}
				if (!okey)
					continue;
			}

			struct zc_uci_opt *opt = calloc(1, sizeof(*opt));
			if (!opt) {
				fclose(fp);
				zc_uci_free(doc);
				return -ENOMEM;
			}
			opt->key = strdup(okey);
			opt->val = strdup(oval);
			if (!opt->key || !opt->val) {
				free(opt->key);
				free(opt->val);
				free(opt);
				fclose(fp);
				zc_uci_free(doc);
				return -ENOMEM;
			}
			opt->is_list = is_list;
			struct zc_uci_opt **ot = &cur_sec->opts;
			while (*ot)
				ot = &(*ot)->next;
			*ot = opt;
		}
	}
	fclose(fp);
	return 0;
}

void zc_uci_free(struct zc_uci_doc *doc)
{
	if (!doc)
		return;
	struct zc_uci_sec *s = doc->secs;
	while (s) {
		struct zc_uci_sec *ns = s->next;
		struct zc_uci_opt *o = s->opts;
		while (o) {
			struct zc_uci_opt *no = o->next;
			free(o->key);
			free(o->val);
			free(o);
			o = no;
		}
		free(s->type);
		free(s->name);
		free(s);
		s = ns;
	}
	doc->secs = NULL;
}

const struct zc_uci_sec *zc_uci_find_named(const struct zc_uci_doc *doc,
					   const char *type, const char *name)
{
	if (!doc)
		return NULL;
	for (const struct zc_uci_sec *s = doc->secs; s; s = s->next) {
		if (type && strcmp(s->type, type) != 0)
			continue;
		if (name && strcmp(s->name, name) != 0)
			continue;
		return s;
	}
	return NULL;
}

const char *zc_uci_get(const struct zc_uci_sec *sec, const char *key,
		       const char *defval)
{
	if (!sec || !key)
		return defval;
	for (const struct zc_uci_opt *o = sec->opts; o; o = o->next) {
		if (!strcmp(o->key, key))
			return o->val ? o->val : defval;
	}
	return defval;
}

bool zc_uci_get_bool(const struct zc_uci_sec *sec, const char *key, bool defval)
{
	const char *v = zc_uci_get(sec, key, NULL);

	if (!v || !*v)
		return defval;
	if (!strcmp(v, "1") || !strcasecmp(v, "true") ||
	    !strcasecmp(v, "yes") || !strcasecmp(v, "on") ||
	    !strcasecmp(v, "enabled"))
		return true;
	if (!strcmp(v, "0") || !strcasecmp(v, "false") ||
	    !strcasecmp(v, "no") || !strcasecmp(v, "off") ||
	    !strcasecmp(v, "disabled"))
		return false;
	return defval;
}

uint32_t zc_uci_get_u32(const struct zc_uci_sec *sec, const char *key,
			uint32_t defval)
{
	const char *v = zc_uci_get(sec, key, NULL);
	char *end = NULL;
	unsigned long long n;

	if (!v || *v < '0' || *v > '9')
		return defval;
	errno = 0;
	n = strtoull(v, &end, 10);
	if (errno == ERANGE || !end || end == v || *end != '\0' ||
	    n > (unsigned long long)UINT32_MAX)
		return defval;
	return (uint32_t)n;
}

int zc_exec_pipe_stdin(char *const argv[], const char *input, size_t input_len)
{
#ifdef ZTE_CORE_UNIT_TEST
	const char *capture_path = getenv("ZTE_CORE_MOCK_PIPE_OUT");
	if (capture_path && *capture_path) {
		FILE *fp = fopen(capture_path, "wb");
		if (!fp)
			return -errno;
		if (input && input_len > 0)
			(void)fwrite(input, 1, input_len, fp);
		fclose(fp);
		return 0;
	}
#endif

	int pfd[2];
	if (pipe(pfd) < 0)
		return -errno;

	pid_t pid = fork();
	if (pid < 0) {
		int err = -errno;
		close(pfd[0]);
		close(pfd[1]);
		return err;
	}
	if (pid == 0) {
		close(pfd[1]);
		if (pfd[0] != STDIN_FILENO) {
			(void)dup2(pfd[0], STDIN_FILENO);
			close(pfd[0]);
		}
		int nullfd = open("/dev/null", O_WRONLY);
		if (nullfd >= 0) {
			if (nullfd != STDOUT_FILENO)
				(void)dup2(nullfd, STDOUT_FILENO);
			if (nullfd != STDERR_FILENO)
				(void)dup2(nullfd, STDERR_FILENO);
			if (nullfd != STDOUT_FILENO && nullfd != STDERR_FILENO)
				close(nullfd);
		}
		execvp(argv[0], argv);
		_exit(127);
	}

	close(pfd[0]);
	signal(SIGPIPE, SIG_IGN);
	size_t off = 0;
	while (input && off < input_len) {
		ssize_t wr = write(pfd[1], input + off, input_len - off);
		if (wr < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		off += (size_t)wr;
	}
	close(pfd[1]);

	int st = 0;
	pid_t wr;
	do {
		wr = waitpid(pid, &st, 0);
	} while (wr < 0 && errno == EINTR);
	if (wr < 0)
		return -errno;
	return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -EIO;
}

int zc_exec_capture(char *const argv[], struct zc_buf *out)
{
	int pfd[2];
	if (pipe(pfd) < 0)
		return -errno;

	pid_t pid = fork();
	if (pid < 0) {
		int err = -errno;
		close(pfd[0]);
		close(pfd[1]);
		return err;
	}
	if (pid == 0) {
		close(pfd[0]);
		if (pfd[1] != STDOUT_FILENO) {
			(void)dup2(pfd[1], STDOUT_FILENO);
			close(pfd[1]);
		}
		int nullfd = open("/dev/null", O_WRONLY);
		if (nullfd >= 0) {
			if (nullfd != STDERR_FILENO) {
				(void)dup2(nullfd, STDERR_FILENO);
				close(nullfd);
			}
		}
		execvp(argv[0], argv);
		_exit(127);
	}

	close(pfd[1]);
	char chunk[2048];
	for (;;) {
		ssize_t n = read(pfd[0], chunk, sizeof(chunk));
		if (n < 0) {
			if (errno == EINTR)
				continue;
			break;
		}
		if (n == 0)
			break;
		zc_buf_putn(out, chunk, (size_t)n);
	}
	close(pfd[0]);

	int st = 0;
	pid_t wr;
	do {
		wr = waitpid(pid, &st, 0);
	} while (wr < 0 && errno == EINTR);
	if (wr < 0)
		return -errno;
	return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -EIO;
}

int zc_uci_run_batch(const char * const *cmds, size_t count)
{
	struct zc_buf sb;
	char *argv[] = { "uci", "-q", "batch", NULL };

	zc_buf_init(&sb, 256);
	for (size_t i = 0; i < count; i++) {
		if (cmds[i] && *cmds[i])
			zc_buf_printf(&sb, "%s\n", cmds[i]);
	}
	if (sb.oom) {
		zc_buf_free(&sb);
		return -ENOMEM;
	}
	int rc = zc_exec_pipe_stdin(argv, sb.data, sb.len);
	zc_buf_free(&sb);
	return rc;
}
