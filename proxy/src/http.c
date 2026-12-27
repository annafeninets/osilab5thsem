#include "common.h"
#include "http.h"
#include <ctype.h>
#include <strings.h>
#include <limits.h>

const char *http_reason(int s)
{
	switch (s) {
	case 200: return "OK";
	case 400: return "Bad Request";
	case 408: return "Request Timeout";
	case 431: return "Request Header Fields Too Large";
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

static int parse_authority(const char *a, size_t n, char **host, char port[8])
{
	const char *hs = a, *he, *ps = NULL;
	if (n == 0)
		return -1;
	if (a[0] == '[') {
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
	snprintf(port, 8, "%d", DEFAULT_PORT);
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
		if (v < 1 || v > TCP_PORT_MAX)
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

	const char *line = p;
	p = next_line(p, end, &ll);
	if (!p || ll < 8) {
		*why = "short request line";
		return -1;
	}

	const char *sp1 = memchr(line, ' ', ll);
	if (!sp1 || sp1 == line) {
		*why = "malformed request line";
		return -1;
	}
	size_t mlen = (size_t)(sp1 - line);
	if (mlen >= sizeof(r->method)) {
		*why = "method too long";
		return -1;
	}
	memcpy(r->method, line, mlen);
	r->method[mlen] = 0;
	r->is_get = (strcmp(r->method, "GET") == 0);

	const char *sp2 = memchr(sp1 + 1, ' ', (size_t)(line + ll - sp1 - 1));
	if (!sp2) {
		*why = "malformed request line";
		return -1;
	}
	const char *uri = sp1 + 1;
	size_t ulen = (size_t)(sp2 - uri);

	const char *ver = sp2 + 1;
	size_t vlen = (size_t)(line + ll - ver);
	if (vlen != 8 || strncmp(ver, "HTTP/1.", 7) != 0 ||
	    (ver[7] != '0' && ver[7] != '1')) {
		*why = "only HTTP/1.0 and HTTP/1.1 are supported";
		return -1;
	}

	char *host = NULL;
	char port[8] = {0};
	const char *path_start;
	size_t path_len;

	if (ulen >= 7 && strncasecmp(uri, "http://", 7) == 0) {
		const char *auth = uri + 7;
		const char *uri_end = uri + ulen;
		const char *slash = memchr(auth, '/', (size_t)(uri_end - auth));
		const char *query = memchr(auth, '?', (size_t)(uri_end - auth));
		if (!slash || (query && query < slash))
			slash = query;
		size_t auth_len = slash ? (size_t)(slash - auth) : (size_t)(uri_end - auth);
		int authority_rc = parse_authority(auth, auth_len, &host, port);
		if (authority_rc != 0) {
			*why = authority_rc == -2 ? "out of memory while parsing authority" :
			                              "bad host in absolute URI";
			return authority_rc;
		}
		if (slash && *slash == '/') {
			path_start = slash;
			path_len = (size_t)(uri + ulen - slash);
		} else if (slash) {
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

	if (ulen >= 7 && strncasecmp(uri, "http://", 7) == 0 &&
	    path_len > 0 && *path_start == '?') {
		r->path = malloc(path_len + 2);
		if (r->path) {
			r->path[0] = '/';
			memcpy(r->path + 1, path_start, path_len);
			r->path[path_len + 1] = 0;
		}
	} else {
		r->path = dupn(path_start, path_len);
	}
	if (!r->path) {
		free(host);
		return -2;
	}

	while (p < end) {
		const char *lp = p;
		p = next_line(p, end, &ll);
		if (!p)
			break;
		if (ll == 0)
			break;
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
				int authority_rc = parse_authority(v, vl, &host, port);
				if (authority_rc != 0) {
					*why = authority_rc == -2 ? "out of memory while parsing Host" :
					                              "bad Host header";
					request_free(r);
					return authority_rc;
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
	size_t klen = strlen(r->host) + 1 + strlen(r->port) + strlen(r->path) + 1;
	r->key = malloc(klen);
	if (!r->key) {
		*why = "out of memory while building cache key";
		request_free(r);
		return -2;
	}
	snprintf(r->key, klen, "%s:%s%s", r->host, r->port, r->path);
	return 0;
}
/* 8. Порт исходного запроса сохраняется при формировании
 * upstream-запроса. Стандартный порт опускается в Host,
 * нестандартный указывается явно.*/
char *http_build_upstream(const request_t *r, size_t *len)
{
	char *req = NULL;
	char *host_header = NULL;
	int is_ipv6 = strchr(r->host, ':') != NULL;
	char default_port[8];
	snprintf(default_port, sizeof(default_port), "%d", DEFAULT_PORT);
	int explicit_nondefault_port = strcmp(r->port, default_port) != 0;
	if (is_ipv6) {
		if (asprintf(&host_header, "[%s]%s%s", r->host,
		             explicit_nondefault_port ? ":" : "",
		             explicit_nondefault_port ? r->port : "") < 0)
			return NULL;
	} else {
		if (asprintf(&host_header, "%s%s%s", r->host,
		             explicit_nondefault_port ? ":" : "",
		             explicit_nondefault_port ? r->port : "") < 0)
			return NULL;
	}
	int n = asprintf(&req,
	                 "%s %s HTTP/1.0\r\n"
	                 "Host: %s\r\n"
	                 "Connection: close\r\n"
	                 "User-Agent: myproxy/1.0\r\n"
	                 "\r\n",
	                 r->method, r->path, host_header);
	free(host_header);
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
	if (!p || ll < 12 || strncmp(buf, "HTTP/1.", 7) != 0 ||
	    (buf[7] != '0' && buf[7] != '1') || buf[8] != ' ' ||
	    !isdigit((unsigned char)buf[9]) ||
	    !isdigit((unsigned char)buf[10]) ||
	    !isdigit((unsigned char)buf[11])) {
		*why = "malformed HTTP status line";
		return -1;
	}
	r->status = (buf[9] - '0') * 100 + (buf[10] - '0') * 10 + (buf[11] - '0');

	unsigned long long content_length = 0;
	int has_length = 0;
	int has_transfer_encoding = 0;
	const char *line_start = p;
	while (p < end) {
		const char *lp = p;
		p = next_line(p, end, &ll);
		if (!p) { *why = "unterminated response header"; return -1; }
		if (ll == 0) break;
		if (ll >= 15 && strncasecmp(lp, "Content-Length:", 15) == 0) {
			const char *v = lp + 15;
			size_t vl = ll - 15;
			while (vl && isspace((unsigned char)*v)) { v++; vl--; }
			while (vl && isspace((unsigned char)v[vl - 1])) vl--;
			if (!vl) { *why = "empty Content-Length"; return -1; }
			unsigned long long value = 0;
			for (size_t i = 0; i < vl; i++) {
				if (!isdigit((unsigned char)v[i])) {
					*why = "invalid Content-Length"; return -1;
				}
				unsigned digit = (unsigned)(v[i] - '0');
				if (value > (ULLONG_MAX - digit) / 10) {
					*why = "Content-Length overflow"; return -1;
				}
				value = value * 10 + digit;
			}
			if (has_length && value != content_length) {
				*why = "conflicting Content-Length headers"; return -1;
			}
			has_length = 1;
			content_length = value;
		} else if (ll >= 18 && strncasecmp(lp, "Transfer-Encoding:", 18) == 0) {
			const char *v = lp + 18;
			size_t vl = ll - 18;
			while (vl && isspace((unsigned char)*v)) { v++; vl--; }
			while (vl && isspace((unsigned char)v[vl - 1])) vl--;
			if (vl == 7 && strncasecmp(v, "chunked", 7) == 0)
				r->chunked = 1;
			has_transfer_encoding = 1;
		}
	}
	if (has_transfer_encoding && !r->chunked) {
		*why = "unsupported Transfer-Encoding";
		return -1;
	}
	if (r->chunked) has_length = 0;
	r->has_cl = has_length;
	r->cl = content_length;

	size_t cap = len + 64;
	r->head = malloc(cap);
	if (!r->head) { *why = "out of memory"; return -2; }
	size_t out = 0;
	const char *status_end = memchr(buf, '\n', len);
	if (!status_end) { response_free(r); *why = "bad status line"; return -1; }
	size_t status_len = (size_t)(status_end - buf) + 1;
	memcpy(r->head, buf, status_len);
	r->head[7] = '0';
	out += status_len;
	p = line_start;
	while (p < end) {
		const char *lp = p;
		p = next_line(p, end, &ll);
		if (!p) { response_free(r); *why = "bad headers"; return -1; }
		if (ll == 0) break;
		int is_te = ll >= 18 && strncasecmp(lp, "Transfer-Encoding:", 18) == 0;
		int is_conn = ll >= 11 && strncasecmp(lp, "Connection:", 11) == 0;
		int is_keep = ll >= 11 && strncasecmp(lp, "Keep-Alive:", 11) == 0;
		int is_cl = ll >= 15 && strncasecmp(lp, "Content-Length:", 15) == 0;
		if (!is_te && !is_conn && !is_keep && !(r->chunked && is_cl)) {
			size_t raw_len = (size_t)(p - lp);
			memcpy(r->head + out, lp, raw_len);
			out += raw_len;
		}
	}
	memcpy(r->head + out, "Connection: close\r\n\r\n", 21);
	out += 21;
	r->head[out] = '\0';
	r->head_len = out;
	return 0;
}