/* See scan_content.h. */
#include <ctype.h>
#include <string.h>
#include <strings.h>
#include "scan_content.h"

const char *content_kind_name(content_kind_t k)
{
    switch (k) {
    case CONTENT_URL: return "web address";
    case CONTENT_WIFI: return "Wi-Fi network";
    case CONTENT_PRODUCT: return "product";
    default: return "text";
    }
}

/* Copy a WIFI: field value up to the next unescaped ';' (backslash escapes \; \, \: \\ \"). */
static const char *wifi_field(const char *p, char *out, size_t len)
{
    size_t n = 0;
    while (*p && *p != ';') {
        if (*p == '\\' && p[1])
            p++;
        if (n + 1 < len)
            out[n++] = *p;
        p++;
    }
    out[n] = 0;
    return p;
}

static bool parse_wifi(const char *t, content_t *c)
{
    if (strncasecmp(t, "WIFI:", 5))
        return false;
    const char *p = t + 5;
    char val[80];
    while (*p) {
        if (*p == ';') {
            p++;
            continue;
        }
        char key = toupper((unsigned char)*p);
        if (p[1] != ':')                        /* unknown layout: skip to next field */
            key = 0;
        p = wifi_field(key ? p + 2 : p, val, sizeof(val));
        if (key == 'S')
            strlcpy(c->ssid, val, sizeof(c->ssid));
        else if (key == 'P')
            strlcpy(c->password, val, sizeof(c->password));
        else if (key == 'T')
            strlcpy(c->security, val, sizeof(c->security));
        else if (key == 'H')
            c->hidden = !strcasecmp(val, "true");
    }
    return c->ssid[0] != 0;
}

static bool all_digits(const char *s)
{
    if (!*s)
        return false;
    for (; *s; s++)
        if (!isdigit((unsigned char)*s))
            return false;
    return true;
}

void content_parse(const char *format, const char *text, content_t *c)
{
    memset(c, 0, sizeof(*c));
    c->kind = CONTENT_TEXT;
    size_t n = strlen(text);
    if (!strncasecmp(text, "http://", 7) || !strncasecmp(text, "https://", 8)) {
        c->kind = CONTENT_URL;
    } else if (parse_wifi(text, c)) {
        c->kind = CONTENT_WIFI;
    } else if (all_digits(text) && (!strncmp(format, "EAN", 3) || !strncmp(format, "UPC", 3)) &&
               (n == 8 || n == 12 || n == 13)) {
        c->kind = CONTENT_PRODUCT;
        if (n == 12)                            /* UPC-A -> GTIN-13 */
            c->product[0] = '0';
        strlcat(c->product, text, sizeof(c->product));
    }
}
