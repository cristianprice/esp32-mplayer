/* Captive-portal protocol helpers. See portal_proto.h. */
#include <string.h>
#include "portal_proto.h"

#define DNS_HEADER_LEN 12
#define DNS_TYPE_A     1
#define DNS_CLASS_IN   1
#define DNS_TTL_S      10    /* short, so the phone forgets the fake answers soon after it leaves the portal */

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)(p[0] << 8 | p[1]);
}

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = v >> 8;
    p[1] = v & 0xff;
}

size_t dns_build_reply(const uint8_t *q, size_t qlen, const uint8_t ip[4], uint8_t *out, size_t outmax)
{
    /* Header (RFC 1035 4.1.1): ID, flags, QDCOUNT, ANCOUNT, NSCOUNT, ARCOUNT */
    if (qlen < DNS_HEADER_LEN || qlen > DNS_MAX_PACKET) return 0;
    if (q[2] & 0x80) return 0;            /* QR set: a response, not a query */
    if ((q[2] >> 3) & 0x0f) return 0;     /* opcode other than standard QUERY */
    if (rd16(q + 4) != 1) return 0;       /* real resolvers always send exactly one question */

    /* Walk the question name: length-prefixed labels ending with a zero byte. Compression pointers
     * (top bits 11) never appear in a query's only question, so they are treated as malformed. */
    size_t p = DNS_HEADER_LEN;
    for (;;) {
        if (p >= qlen) return 0;          /* name runs past the packet */
        uint8_t len = q[p];
        if (len == 0) {
            p++;
            break;
        }
        if (len & 0xc0) return 0;
        p += 1 + (size_t)len;
        if (p - DNS_HEADER_LEN > 255) return 0;   /* names are at most 255 bytes on the wire */
    }
    if (p + 4 > qlen) return 0;           /* QTYPE + QCLASS missing */
    uint16_t qtype = rd16(q + p);
    uint16_t qclass = rd16(q + p + 2) & 0x7fff;   /* top bit is the mDNS "unicast response" flag */
    size_t qend = p + 4;
    bool answer = qtype == DNS_TYPE_A && qclass == DNS_CLASS_IN;
    size_t len = qend + (answer ? DNS_ANSWER_LEN : 0);
    if (len > outmax) return 0;

    /* Echo the header and the question; anything after it (EDNS OPT and other additional records) is
     * dropped, which is why ARCOUNT becomes 0. */
    memcpy(out, q, qend);
    out[2] = 0x84 | (q[2] & 0x01);        /* QR=1, opcode 0, AA=1, keep the client's RD bit */
    out[3] = 0x80;                        /* RA=1, RCODE=0 (NOERROR) */
    wr16(out + 6, answer ? 1 : 0);        /* ANCOUNT */
    wr16(out + 8, 0);                     /* NSCOUNT */
    wr16(out + 10, 0);                    /* ARCOUNT */
    if (answer) {
        uint8_t *a = out + qend;
        wr16(a, 0xc000 | DNS_HEADER_LEN); /* name: pointer to the question's name */
        wr16(a + 2, DNS_TYPE_A);
        wr16(a + 4, DNS_CLASS_IN);
        wr16(a + 6, 0);                   /* TTL, 32 bits */
        wr16(a + 8, DNS_TTL_S);
        wr16(a + 10, 4);                  /* RDLENGTH */
        memcpy(a + 12, ip, 4);
    }
    return len;
}

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

bool form_get_field(const char *body, const char *name, char *out, size_t outmax)
{
    if (outmax == 0) return false;
    size_t nlen = strlen(name);
    const char *s = body;
    while (*s) {
        /* s points at the start of one "key=value" pair */
        const char *end = strchr(s, '&');
        if (!end) end = s + strlen(s);
        if ((size_t)(end - s) > nlen && !strncmp(s, name, nlen) && s[nlen] == '=') {
            size_t o = 0;
            for (const char *v = s + nlen + 1; v < end && o + 1 < outmax; v++) {
                if (*v == '+') {
                    out[o++] = ' ';
                } else if (*v == '%' && end - v >= 3 && hex_val(v[1]) >= 0 && hex_val(v[2]) >= 0) {
                    out[o++] = (char)(hex_val(v[1]) << 4 | hex_val(v[2]));
                    v += 2;
                } else {
                    out[o++] = *v;   /* includes a stray '%' that is not followed by two hex digits */
                }
            }
            out[o] = 0;
            return true;
        }
        s = *end ? end + 1 : end;
    }
    out[0] = 0;
    return false;
}

bool html_escape(const char *src, char *out, size_t outmax)
{
    if (outmax == 0) return false;
    size_t o = 0;
    for (; *src; src++) {
        const char *rep = NULL;
        switch (*src) {
        case '&': rep = "&amp;"; break;
        case '<': rep = "&lt;"; break;
        case '>': rep = "&gt;"; break;
        case '"': rep = "&quot;"; break;
        case '\'': rep = "&#39;"; break;
        }
        size_t n = rep ? strlen(rep) : 1;
        if (o + n + 1 > outmax) {
            out[o] = 0;
            return false;
        }
        if (rep) memcpy(out + o, rep, n);
        else out[o] = *src;
        o += n;
    }
    out[o] = 0;
    return true;
}
