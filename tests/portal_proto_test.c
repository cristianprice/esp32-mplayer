/* Host test for src/portal/portal_proto.c:
 * cc -Wall -Wextra -Werror -Isrc/portal tests/portal_proto_test.c src/portal/portal_proto.c && ./a.out */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "portal_proto.h"

static const uint8_t AP_IP[4] = {192, 168, 4, 1};

/* Writes a query for name (dotted) with the given type into buf; returns its length */
static size_t make_query(uint8_t *buf, const char *name, uint16_t qtype)
{
    const uint8_t hdr[12] = {0xbe, 0xef, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0};   /* ID, RD=1, QDCOUNT=1 */
    memcpy(buf, hdr, sizeof(hdr));
    size_t p = 12;
    while (*name) {
        const char *dot = strchr(name, '.');
        size_t n = dot ? (size_t)(dot - name) : strlen(name);
        buf[p++] = (uint8_t)n;
        memcpy(buf + p, name, n);
        p += n;
        name += n + (dot ? 1 : 0);
    }
    buf[p++] = 0;
    buf[p++] = qtype >> 8;
    buf[p++] = qtype & 0xff;
    buf[p++] = 0;
    buf[p++] = 1;   /* class IN */
    return p;
}

/* An A query gets one answer pointing at the AP, with the question echoed */
static void answers_a_query_with_ap_ip(void)
{
    uint8_t q[DNS_MAX_PACKET], r[DNS_MAX_PACKET + DNS_ANSWER_LEN];
    size_t qlen = make_query(q, "connectivitycheck.gstatic.com", 1);
    size_t n = dns_build_reply(q, qlen, AP_IP, r, sizeof(r));
    assert(n == qlen + DNS_ANSWER_LEN);
    assert(r[0] == 0xbe && r[1] == 0xef);           /* same ID */
    assert(r[2] == 0x85 && r[3] == 0x80);           /* QR, AA, RD kept, RA, NOERROR */
    assert(r[4] == 0 && r[5] == 1);                 /* QDCOUNT */
    assert(r[6] == 0 && r[7] == 1);                 /* ANCOUNT */
    assert(r[10] == 0 && r[11] == 0);               /* ARCOUNT */
    assert(!memcmp(r + 12, q + 12, qlen - 12));     /* question echoed */
    const uint8_t ans[16] = {0xc0, 0x0c, 0, 1, 0, 1, 0, 0, 0, 10, 0, 4, 192, 168, 4, 1};
    assert(!memcmp(r + qlen, ans, sizeof(ans)));
}

/* AAAA (and any other type) gets NOERROR with no answer, so the phone uses IPv4 */
static void aaaa_query_gets_empty_answer(void)
{
    uint8_t q[DNS_MAX_PACKET], r[DNS_MAX_PACKET];
    size_t qlen = make_query(q, "captive.apple.com", 28);
    size_t n = dns_build_reply(q, qlen, AP_IP, r, sizeof(r));
    assert(n == qlen);
    assert(r[2] & 0x80);
    assert((r[3] & 0x0f) == 0);
    assert(r[6] == 0 && r[7] == 0);
}

/* An EDNS OPT record after the question is dropped from the reply */
static void drops_additional_records(void)
{
    uint8_t q[DNS_MAX_PACKET], r[DNS_MAX_PACKET + DNS_ANSWER_LEN];
    size_t qlen = make_query(q, "www.msftconnecttest.com", 1);
    const uint8_t opt[11] = {0, 0, 41, 0x10, 0, 0, 0, 0, 0, 0, 0};
    memcpy(q + qlen, opt, sizeof(opt));
    q[11] = 1;   /* ARCOUNT = 1 */
    size_t n = dns_build_reply(q, qlen + sizeof(opt), AP_IP, r, sizeof(r));
    assert(n == qlen + DNS_ANSWER_LEN);
    assert(r[10] == 0 && r[11] == 0);
    assert(r[qlen] == 0xc0 && r[qlen + 1] == 0x0c);
}

/* Packets that are not a single well-formed question are ignored */
static void ignores_bad_packets(void)
{
    uint8_t q[DNS_MAX_PACKET], r[DNS_MAX_PACKET + DNS_ANSWER_LEN];
    size_t qlen = make_query(q, "example.com", 1);

    assert(dns_build_reply(q, 11, AP_IP, r, sizeof(r)) == 0);            /* shorter than a header */
    assert(dns_build_reply(q, qlen - 1, AP_IP, r, sizeof(r)) == 0);      /* class cut off */
    assert(dns_build_reply(q, 16, AP_IP, r, sizeof(r)) == 0);            /* name cut off */
    assert(dns_build_reply(q, qlen, AP_IP, r, qlen) == 0);               /* no room for the answer */

    q[2] |= 0x80;                                                        /* a response */
    assert(dns_build_reply(q, qlen, AP_IP, r, sizeof(r)) == 0);
    q[2] = 0x01 | (2 << 3);                                              /* opcode STATUS */
    assert(dns_build_reply(q, qlen, AP_IP, r, sizeof(r)) == 0);
    q[2] = 0x01;
    q[5] = 2;                                                            /* two questions */
    assert(dns_build_reply(q, qlen, AP_IP, r, sizeof(r)) == 0);
    q[5] = 0;                                                            /* none */
    assert(dns_build_reply(q, qlen, AP_IP, r, sizeof(r)) == 0);
    q[5] = 1;
    q[12] = 0xc0;                                                        /* compression pointer as name */
    assert(dns_build_reply(q, qlen, AP_IP, r, sizeof(r)) == 0);

    /* A name longer than 255 bytes: five 63-byte labels */
    uint8_t big[DNS_MAX_PACKET] = {0, 1, 1, 0, 0, 1};
    size_t p = 12;
    for (int i = 0; i < 5; i++) {
        big[p++] = 63;
        memset(big + p, 'a', 63);
        p += 63;
    }
    big[p++] = 0;
    big[p++] = 0, big[p++] = 1, big[p++] = 0, big[p++] = 1;
    assert(dns_build_reply(big, p, AP_IP, r, sizeof(r)) == 0);
}

/* Form fields are found by exact name and URL-decoded */
static void decodes_form_fields(void)
{
    char v[64];
    const char *body = "s=My+Net%21&pass=x&p=a%2Bb%20c%26d%3D&o=";
    assert(form_get_field(body, "s", v, sizeof(v)) && !strcmp(v, "My Net!"));
    assert(form_get_field(body, "p", v, sizeof(v)) && !strcmp(v, "a+b c&d="));
    assert(form_get_field(body, "pass", v, sizeof(v)) && !strcmp(v, "x"));
    assert(form_get_field(body, "o", v, sizeof(v)) && v[0] == 0);   /* present but empty */
    assert(!form_get_field(body, "x", v, sizeof(v)) && v[0] == 0);
    assert(form_get_field("p=100%", "p", v, sizeof(v)) && !strcmp(v, "100%"));   /* stray percent kept */
    assert(form_get_field("p=%zz", "p", v, sizeof(v)) && !strcmp(v, "%zz"));
    assert(form_get_field("p=abcdef", "p", v, 4) && !strcmp(v, "abc"));          /* truncated */
}

/* Network names are escaped for HTML text and attributes */
static void escapes_html(void)
{
    char out[64];
    assert(html_escape("<b>\"Tom's\" & co</b>", out, sizeof(out)));
    assert(!strcmp(out, "&lt;b&gt;&quot;Tom&#39;s&quot; &amp; co&lt;/b&gt;"));
    assert(!html_escape("a&b", out, 5) && !strcmp(out, "a"));   /* "&amp;" does not fit: stops before it */
    assert(html_escape("", out, 1) && out[0] == 0);
}

int main(void)
{
    answers_a_query_with_ap_ip();
    aaaa_query_gets_empty_answer();
    drops_additional_records();
    ignores_bad_packets();
    decodes_form_fields();
    escapes_html();
    puts("portal_proto_test: all passed");
    return 0;
}
