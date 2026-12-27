#include "../src/http.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

static int tests;
static int failed;
#define TEST(name) do { tests++; fprintf(stderr, "[TEST] %s\n", #name); name(); } while (0)
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); failed++; return; } } while (0)

static void test_absolute_uri_and_query(void)
{
    const char *wire = "GET http://example.test?x=1 HTTP/1.1\r\nHost: ignored.test\r\n\r\n";
    request_t r;
    const char *why = NULL;
    CHECK(http_parse_request(wire, strlen(wire), &r, &why) == 0);
    CHECK(r.is_get == 1);
    CHECK(strcmp(r.host, "example.test") == 0);
    CHECK(strcmp(r.port, "80") == 0);
    CHECK(strcmp(r.path, "/?x=1") == 0);
    request_free(&r);
}

static void test_origin_form_host_and_non_get(void)
{
    const char *wire = "POST /submit HTTP/1.0\r\nHost: example.test:8081\r\n\r\n";
    request_t r;
    const char *why = NULL;
    CHECK(http_parse_request(wire, strlen(wire), &r, &why) == 0);
    CHECK(r.is_get == 0);
    CHECK(strcmp(r.host, "example.test") == 0);
    CHECK(strcmp(r.port, "8081") == 0);
    CHECK(strcmp(r.path, "/submit") == 0);
    request_free(&r);
}

static void test_rejects_http_2_request_line(void)
{
    const char *wire = "GET / HTTP/2.0\r\nHost: example.test\r\n\r\n";
    request_t r;
    const char *why = NULL;
    CHECK(http_parse_request(wire, strlen(wire), &r, &why) == -1);
}

static void test_chunked_response_header_rewrite(void)
{
    const char *wire = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nTransfer-Encoding: chunked\r\nConnection: keep-alive\r\n\r\n";
    response_t r;
    const char *why = NULL;
    CHECK(http_parse_response(wire, strlen(wire), &r, &why) == 0);
    CHECK(r.status == 200);
    CHECK(r.chunked == 1);
    CHECK(r.has_cl == 0);
    CHECK(strncmp(r.head, "HTTP/1.0 200", 12) == 0);
    CHECK(strstr(r.head, "Transfer-Encoding:") == NULL);
    CHECK(strstr(r.head, "Connection: close") != NULL);
    response_free(&r);
}

static void test_rejects_conflicting_content_lengths(void)
{
    const char *wire = "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nContent-Length: 5\r\n\r\n";
    response_t r;
    const char *why = NULL;
    CHECK(http_parse_response(wire, strlen(wire), &r, &why) == -1);
}

static void test_rejects_unsupported_transfer_encoding(void)
{
    const char *wire = "HTTP/1.1 200 OK\r\nTransfer-Encoding: gzip\r\n\r\n";
    response_t r;
    const char *why = NULL;
    CHECK(http_parse_response(wire, strlen(wire), &r, &why) == -1);
}

static void test_upstream_preserves_nondefault_port(void)
{
    request_t r;
    memset(&r, 0, sizeof(r));
    strcpy(r.method, "GET");
    r.host = "example.test";
    strcpy(r.port, "8081");
    r.path = "/resource";
    size_t len = 0;
    char *wire = http_build_upstream(&r, &len);
    CHECK(wire != NULL);
    CHECK(strstr(wire, "Host: example.test:8081\r\n") != NULL);
    CHECK(strstr(wire, "GET /resource HTTP/1.0\r\n") != NULL);
    free(wire);
}

static void test_upstream_omits_default_port(void)
{
    request_t r;
    memset(&r, 0, sizeof(r));
    strcpy(r.method, "GET");
    r.host = "example.test";
    strcpy(r.port, "80");
    r.path = "/";
    size_t len = 0;
    char *wire = http_build_upstream(&r, &len);
    CHECK(wire != NULL);
    CHECK(strstr(wire, "Host: example.test\r\n") != NULL);
    CHECK(strstr(wire, "Host: example.test:80\r\n") == NULL);
    free(wire);
}

int main(void)
{
    TEST(test_absolute_uri_and_query);
    TEST(test_origin_form_host_and_non_get);
    TEST(test_rejects_http_2_request_line);
    TEST(test_chunked_response_header_rewrite);
    TEST(test_rejects_conflicting_content_lengths);
    TEST(test_rejects_unsupported_transfer_encoding);
    TEST(test_upstream_preserves_nondefault_port);
    TEST(test_upstream_omits_default_port);
    fprintf(stderr, "\n%d HTTP tests, %d failed\n", tests, failed);
    return failed ? 1 : 0;
}
