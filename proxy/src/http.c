#include "common.h"
#include "http.h"
#include <ctype.h>
#include <strings.h>

const char *http_reason(int s)
{
	switch (s) {
	case 200: return "OK";
	case 400: return "Bad Request";
	case 500: return "Internal Server Error";
	case 501: return "Not Implemented";
	case 502: return "Bad Gateway";
	case 503: return "Service Unavailable";
	case 504: return "Gateway Timeout";
	default:  return "Status";
	}
}

size_t http_build_error(char *dst, size_t cap, int status, const char *msg)
{
	char body[512];
	int bl = snprintf(body, sizeof(body), "%d %s: %s\n",
	                  status, http_reason(status), msg);
	if (bl < 0 || (size_t)bl >= sizeof(body))
		bl = (int)sizeof(body) - 1;
	int n = snprintf(dst, cap,
	                 "HTTP/1.0 %d %s\r\n"
	                 "Content-Type: text/plain; charset=utf-8\r\n"
	                 "Content-Length: %d\r\n"
	                 "Connection: close\r\n\r\n%.*s",
	                 status, http_reason(status), bl, bl, body);
	if (n < 0 || (size_t)n >= cap)
		return 0;
	return (size_t)n;
}

void request_free(request_t *r)
{
	free(r->host);
	free(r->path);
	free(r->key);
	memset(r, 0, sizeof(*r));
}

void response_free(response_t *r)
{
	free(r->head);
	memset(r, 0, sizeof(*r));
}

static char *dupn(const char *s, size_t n)
{
	char *r = malloc(n + 1);
	if (!r)
		return NULL;
	memcpy(r, s, n);
	r[n] = 0;
	return r;
}

static const char *next_line(const char *p, const char *end, size_t *len)
{
	const char *nl = memchr(p, '\n', (size_t)(end - p));
	if (!nl)
		return NULL;
	size_t l = (size_t)(nl - p);
	if (l > 0 && p[l - 1] == '\r')
		l--;
	*len = l;
	return nl + 1;
}

/* authority → host + port */
static int parse_authority(const char *a, size_t n, char **host, char port[8])
{
	const char *hs = a, *he, *ps = NULL;
	if (n == 0)
		return -1;
	if (a[0] == '[') { /* IPv6 */
		const char *rb = memchr(a, ']', n);
		if (!rb)
			return -1;
		hs = a + 1;
		he = rb;
		if (rb + 1 < a + n) {
			if (rb[1] != ':')
				return -1;
			ps = rb + 2;
		}
	} else {
		const char *c = memchr(a, ':', n);
		he = c ? c : a + n;
		if (c)
			ps = c + 1;
	}
	if (he == hs)
		return -1;
	strcpy(port, "80");
	if (ps) {
		size_t pl = (size_t)(a + n - ps);
		if (pl == 0 || pl > 5)
			return -1;
		long v = 0;
		for (size_t i = 0; i < pl; i++) {
			if (!isdigit((unsigned char)ps[i]))
				return -1;
			v = v * 10 + (ps[i] - '0');
		}
		if (v < 1 || v > 65535)
			return -1;
		memcpy(port, ps, pl);
		port[pl] = 0;
	}
	*host = dupn(hs, (size_t)(he - hs));
	return *host ? 0 : -2;
}

int http_parse_request(const char *buf, size_t len, request_t *r, const char **why)
{
	memset(r, 0, sizeof(*r));
	*why = "bad request";
	const char *end = buf + len;
	const char *p = buf;
	size_t ll;

	/* request-line */
	p = next_line(p, end, &ll);
	if (!p || ll == 0) {
		*why = "missing request line";
		return -1;
	}
	const char *line = buf;
	const char *sp1 = memchr(line, ' ', ll);
	if (!sp1) {
		*why = "malformed request line";
		return -1;
	}
	size_t mlen = (size_t)(sp1 - line);
	if (mlen == 0 || mlen >= sizeof(r->method)) {
		*why = "bad method";
		return -1;
	}
	memcpy(r->method, line, mlen);
	r->method[mlen] = 0;
	r->is_get = (strcasecmp(r->method, "GET") == 0);

	const char *sp2 = memchr(sp1 + 1, ' ', (size_t)(line + ll - sp1 - 1));
	if (!sp2) {
		*why = "malformed request line";
		return -1;
	}
	const char *uri = sp1 + 1;
	size_t ulen = (size_t)(sp2 - uri);

	/* path: absolute-form или origin-form */
	char *host = NULL;
	char port[8] = "80";
	const char *path_start;
	size_t path_len;

	if (ulen >= 7 && strncasecmp(uri, "http://", 7) == 0) {
		const char *auth = uri + 7;
		const char *slash = memchr(auth, '/', (size_t)(uri + ulen - auth));
		size_t auth_len = slash ? (size_t)(slash - auth) : (size_t)(uri + ulen - auth);
		if (parse_authority(auth, auth_len, &host, port) != 0) {
			*why = "bad host in absolute URI";
			return -1;
		}
		if (slash) {
			path_start = slash;
			path_len = (size_t)(uri + ulen - slash);
		} else {
			path_start = "/";
			path_len = 1;
		}
	} else {
		path_start = uri;
		path_len = ulen;
	}

	r->path = dupn(path_start, path_len);
	if (!r->path) {
		free(host);
		return -2;
	}

	/* заголовки — ищем Host */
	while (p < end) {
		const char *lp = p;
		p = next_line(p, end, &ll);
		if (!p)
			break;
		if (ll == 0)
			break; /* пустая строка — конец заголовков */
		if (ll >= 5 && strncasecmp(lp, "Host:", 5) == 0) {
			const char *v = lp + 5;
			size_t vl = ll - 5;
			while (vl && isspace((unsigned char)*v)) {
				v++;
				vl--;
			}
			while (vl && isspace((unsigned char)v[vl - 1]))
				vl--;
			if (!host && vl > 0) {
				if (parse_authority(v, vl, &host, port) != 0) {
					*why = "bad Host header";
					request_free(r);
					return -1;
				}
			}
		}
	}

	if (!host) {
		*why = "Host header required";
		request_free(r);
		return -1;
	}
	r->host = host;
	memcpy(r->port, port, sizeof(r->port));

	/* ключ кэша: host:port/path */
	size_t klen = strlen(host) + 1 + strlen(port) + strlen(r->path) + 1;
	r->key = xmalloc(klen);
	snprintf(r->key, klen, "%s:%s%s", host, port, r->path);
	return 0;
}

char *http_build_upstream(const request_t *r, size_t *len)
{
	/* HTTP/1.0, Connection: close — проще всего для одного запроса */
	char *req = NULL;
	int n = asprintf(&req,
	                 "%s %s HTTP/1.0\r\n"
	                 "Host: %s%s%s\r\n"
	                 "Connection: close\r\n"
	                 "User-Agent: simple-proxy/1.0\r\n"
	                 "\r\n",
	                 r->method, r->path,
	                 r->host,
	                 strcmp(r->port, "80") ? ":" : "",
	                 strcmp(r->port, "80") ? r->port : "");
	if (n < 0)
		return NULL;
	*len = (size_t)n;
	return req;
}

int http_parse_response(const char *buf, size_t len, response_t *r, const char **why)
{
	memset(r, 0, sizeof(*r));
	*why = "bad response";
	const char *end = buf + len;
	const char *p = buf;
	size_t ll;

	p = next_line(p, end, &ll);
	if (!p || ll < 12) {
		*why = "short status line";
		return -1;
	}
	/* HTTP/1.x NNN */
	if (ll < 12 || strncmp(buf, "HTTP/1.", 7) != 0) {
		*why = "not HTTP/1.x";
		return -1;
	}
	const char *code = buf + 9;
	if (!isdigit((unsigned char)code[0]) ||
	    !isdigit((unsigned char)code[1]) ||
	    !isdigit((unsigned char)code[2])) {
		*why = "bad status code";
		return -1;
	}
	r->status = (code[0] - '0') * 100 + (code[1] - '0') * 10 + (code[2] - '0');

	while (p < end) {
		const char *lp = p;
		p = next_line(p, end, &ll);
		if (!p)
			break;
		if (ll == 0)
			break;
		if (ll >= 15 && strncasecmp(lp, "Content-Length:", 15) == 0) {
			const char *v = lp + 15;
			size_t vl = ll - 15;
			while (vl && isspace((unsigned char)*v)) {
				v++;
				vl--;
			}
			unsigned long long cl = 0;
			for (size_t i = 0; i < vl; i++) {
				if (!isdigit((unsigned char)v[i]))
					break;
				cl = cl * 10 + (v[i] - '0');
			}
			r->has_cl = 1;
			r->cl = cl;
		}
	}

	r->head = dupn(buf, len);
	if (!r->head)
		return -2;
	r->head_len = len;
	return 0;
}
