#pragma once
/*
 * Captive-portal protocol helpers: the DNS answer builder, form-field decoding and HTML escaping.
 * Plain C with no ESP-IDF dependency and no allocation (callers pass the buffers), so the same file is
 * tested on the host: cc -Isrc/portal tests/portal_proto_test.c src/portal/portal_proto.c && ./a.out
 */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DNS_MAX_PACKET 512   /* classic UDP DNS message limit (RFC 1035 4.2.1); longer queries are ignored */
#define DNS_ANSWER_LEN 16    /* bytes one A record adds to the reply */

/* Builds the reply to one DNS query packet. An A/IN question is answered with ip (4 bytes, network order);
 * any other type (AAAA, HTTPS, ...) gets an empty NOERROR answer so clients fall back to IPv4.
 * Returns the reply length, or 0 if the packet must be ignored (not a standard query, not exactly one
 * question, malformed or truncated name, or out too small). */
size_t dns_build_reply(const uint8_t *query, size_t qlen, const uint8_t ip[4], uint8_t *out, size_t outmax);

/* Looks up field name in a NUL-terminated application/x-www-form-urlencoded body ("a=1&b=x+y%21") and
 * URL-decodes its value into out ('+' is a space, %XX a byte). The result is NUL-terminated and truncated
 * to outmax-1 bytes. Returns true if the field is present (possibly empty). */
bool form_get_field(const char *body, const char *name, char *out, size_t outmax);

/* Copies src into out with & < > " ' replaced by HTML entities, so a network name can be put inside page
 * text or an attribute value. Returns false (out still NUL-terminated) if it did not fit.
 * Worst case out needs 6 * strlen(src) + 1 bytes. */
bool html_escape(const char *src, char *out, size_t outmax);
