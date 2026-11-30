/*
 * RX8130CE real-time clock on the Tab5's internal I2C bus (address 0x32).
 * Time is stored as UTC in BCD registers 0x10..0x16. The VLF flag (register
 * 0x1D bit 1) means the clock lost power and its time is not valid.
 */
#include <string.h>
#include <sys/time.h>
#include "esp_log.h"
#include "esp_check.h"
#include "driver/i2c_master.h"
#include "nvs.h"
#include "bsp/esp-bsp.h"
#include "tab5.h"
#include "tab5_internal.h"

static const char *TAG = "tab5_rtc";
static i2c_master_dev_handle_t s_rtc;

#define RTC_ADDR      0x32
#define REG_SEC       0x10
#define REG_FLAG      0x1D
#define REG_CTRL0     0x1E
#define FLAG_VLF      0x02
#define CTRL0_STOP    0x40

static uint8_t bcd2bin(uint8_t v) { return (v >> 4) * 10 + (v & 0x0f); }
static uint8_t bin2bcd(int v) { return (uint8_t)(((v / 10) << 4) | (v % 10)); }

static esp_err_t rtc_dev(void)
{
    if (s_rtc) {
        return ESP_OK;
    }
    i2c_device_config_t cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = RTC_ADDR, .scl_speed_hz = 400000,
    };
    return i2c_master_bus_add_device(bsp_i2c_get_handle(), &cfg, &s_rtc);
}

static esp_err_t rd(uint8_t reg, uint8_t *buf, size_t n)
{
    return i2c_master_transmit_receive(s_rtc, &reg, 1, buf, n, 100);
}

static esp_err_t wr(uint8_t reg, const uint8_t *buf, size_t n)
{
    uint8_t tmp[8];
    tmp[0] = reg;
    memcpy(tmp + 1, buf, n);
    return i2c_master_transmit(s_rtc, tmp, n + 1, 100);
}

esp_err_t tab5_rtc_read(struct tm *utc)
{
    ESP_RETURN_ON_ERROR(rtc_dev(), TAG, "no RTC");
    uint8_t flag = 0, r[7];
    ESP_RETURN_ON_ERROR(rd(REG_FLAG, &flag, 1), TAG, "read flag");
    ESP_RETURN_ON_ERROR(rd(REG_SEC, r, 7), TAG, "read time");
    memset(utc, 0, sizeof(*utc));
    utc->tm_sec = bcd2bin(r[0] & 0x7f);
    utc->tm_min = bcd2bin(r[1] & 0x7f);
    utc->tm_hour = bcd2bin(r[2] & 0x3f);
    utc->tm_mday = bcd2bin(r[4] & 0x3f);
    utc->tm_mon = bcd2bin(r[5] & 0x1f) - 1;
    utc->tm_year = bcd2bin(r[6]) + 100;
    if ((flag & FLAG_VLF) || utc->tm_mon < 0 || utc->tm_mon > 11 || utc->tm_mday < 1) {
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

esp_err_t tab5_rtc_write(const struct tm *utc)
{
    ESP_RETURN_ON_ERROR(rtc_dev(), TAG, "no RTC");
    uint8_t ctrl = 0;
    ESP_RETURN_ON_ERROR(rd(REG_CTRL0, &ctrl, 1), TAG, "read ctrl");
    uint8_t v = ctrl | CTRL0_STOP;
    ESP_RETURN_ON_ERROR(wr(REG_CTRL0, &v, 1), TAG, "stop");
    uint8_t r[7] = {
        bin2bcd(utc->tm_sec), bin2bcd(utc->tm_min), bin2bcd(utc->tm_hour),
        (uint8_t)(1 << (utc->tm_wday % 7)), bin2bcd(utc->tm_mday), bin2bcd(utc->tm_mon + 1),
        bin2bcd(utc->tm_year % 100),
    };
    esp_err_t err = wr(REG_SEC, r, 7);
    v = ctrl & ~CTRL0_STOP;
    wr(REG_CTRL0, &v, 1);
    uint8_t flag = 0;
    if (err == ESP_OK && rd(REG_FLAG, &flag, 1) == ESP_OK && (flag & FLAG_VLF)) {
        flag &= ~FLAG_VLF;
        wr(REG_FLAG, &flag, 1);
    }
    return err;
}

esp_err_t tab5_rtc_save_system_time(void)
{
    time_t now = time(NULL);
    struct tm utc;
    gmtime_r(&now, &utc);
    esp_err_t err = tab5_rtc_write(&utc);
    ESP_LOGI(TAG, "saved %04d-%02d-%02d %02d:%02d:%02d UTC to RTC: %s", utc.tm_year + 1900, utc.tm_mon + 1,
             utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec, esp_err_to_name(err));
    return err;
}

bool tab5_time_valid(void)
{
    return time(NULL) > 1735689600;   /* after 2025-01-01 */
}

void tab5_time_set_timezone(const char *posix_tz, bool save)
{
    setenv("TZ", posix_tz, 1);
    tzset();
    if (save) {
        nvs_handle_t h;
        if (nvs_open("tab5", NVS_READWRITE, &h) == ESP_OK) {
            nvs_set_str(h, "tz", posix_tz);
            nvs_commit(h);
            nvs_close(h);
        }
    }
}

void tab5_time_get_timezone(char *buf, size_t len)
{
    const char *tz = getenv("TZ");
    snprintf(buf, len, "%s", tz ? tz : TAB5_DEFAULT_TZ);
}

static void cmd_tz(const char *args)
{
    if (*args) {
        /* tools/tab5.py puts quotes around words with commas (every zone with summer
         * time): drop them, else the quotes become part of the zone and it is invalid. */
        char tz[64];
        snprintf(tz, sizeof(tz), "%s", args);
        char *p = tz;
        size_t n = strlen(p);
        if (n >= 2 && p[0] == '"' && p[n - 1] == '"') {
            p[n - 1] = 0;
            p++;
        }
        tab5_time_set_timezone(p, true);
    }
    char tz[64], now[64];
    tab5_time_get_timezone(tz, sizeof(tz));
    time_t t = time(NULL);
    struct tm lt;
    localtime_r(&t, &lt);
    strftime(now, sizeof(now), "%Y-%m-%d %H:%M:%S %Z", &lt);
    tab5_remote_reply("tz %s", tz);
    tab5_remote_reply("local %s%s", now, tab5_time_valid() ? "" : " (clock not set)");
}

void tab5_rtc_init(void)
{
    tab5_remote_add_command("tz", "[POSIX_TZ] show / set the time zone, e.g. tz AST4ADT,M3.2.0,M11.1.0 (Halifax, NS; the default), tz UTC0", cmd_tz);

    struct tm utc;
    esp_err_t err = tab5_rtc_read(&utc);
    if (err != ESP_OK || utc.tm_year < 125) {
        ESP_LOGI(TAG, "RTC has no valid time (%s); clock starts at 1970 until Wi-Fi time sync",
                 err == ESP_OK ? "year too old" : esp_err_to_name(err));
        return;
    }
    /* timegm() equivalent: mktime with TZ unset is UTC at this point in boot. */
    time_t t = mktime(&utc);
    struct timeval tv = { .tv_sec = t };
    settimeofday(&tv, NULL);
    ESP_LOGI(TAG, "system clock set from RTC: %04d-%02d-%02d %02d:%02d:%02d UTC", utc.tm_year + 1900,
             utc.tm_mon + 1, utc.tm_mday, utc.tm_hour, utc.tm_min, utc.tm_sec);
}

void tab5_tz_init(void)
{
    char tz[64] = TAB5_DEFAULT_TZ;    /* used until a time zone is saved */
    size_t len = sizeof(tz);
    nvs_handle_t h;
    if (nvs_open("tab5", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_str(h, "tz", tz, &len);
        nvs_close(h);
    }
    tab5_time_set_timezone(tz, false);
}
