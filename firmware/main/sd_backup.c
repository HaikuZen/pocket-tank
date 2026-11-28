/* sd_backup.c - the board's tanks to an SD card and back, at boot (sd_backup.h).
 *
 * The file (little-endian):
 *   header, 32 bytes: "PTSD", u16 version (1), u16 header size (32), u16 TANK_W, u16 TANK_H, u32 keys, u32 sectors,
 *                     u32 body bytes, u32 the body's CRC-32, u32 reserved (0)
 *   body:   each key:    u8 nvs type, u8 namespace length, u8 key length, u8 0, u32 value length, namespace, key, value
 *           each sector: u32 offset in the shelf's area (4 KB aligned), 4096 bytes
 * The cards: the CrowPanel's slot is SDMMC slot 0, 1-bit (CLK 43, CMD 44, D0 39; its IO from LDO4 at 3.3 V; slot 1 is
 * esp_hosted's, never touched); the FNK0115's is SPI (CS 10, SCK 12, MISO 13, MOSI 11) on SPI2. */
#include "sd_backup.h"
#include "tank.h"
#include "esp_log.h"
#include "esp_idf_version.h"
#include "esp_attr.h"
#include "esp_system.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include "esp_rom_crc.h"
#include "esp_rom_sys.h"                        /* esp_rom_delay_us */
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#if defined(TANK_WIDE_1024)
#include "driver/sdmmc_host.h"
#include "esp_ldo_regulator.h"
#else
#include "driver/sdspi_host.h"
#include "driver/spi_master.h"
#endif
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static const char *TAG = "sdcard";
#define SDB_MAGIC    0x50545344u                 /* the request word: "PTSD" */
#define SDB_NOTE_OK  0x4e4f5445u                 /* the note is good: "NOTE" */
#define MOUNT        "/sd"
#define DIR_PATH     MOUNT "/PTANK"
#define FILE_PATH    DIR_PATH "/TANK.PTB"
#define TMP_PATH     DIR_PATH "/TANK.TMP"
#define BEFORE_PATH  DIR_PATH "/BEFORE.PTB"
#define BEFORE_TMP   DIR_PATH "/BEFORE.TMP"
#define HDR_SIZE     32
#define FILE_VER     1
#define SECT         4096
#define SHELF_BASE   0x10000                     /* the shelf's area of `storage` (persist_port_esp.c): its first 64 KB are the rescue copy's */
#define VAL_MAX      (64 * 1024)                 /* the longest value a file may carry (a save is a few KB) */

RTC_NOINIT_ATTR static uint32_t s_req, s_req_check;
RTC_NOINIT_ATTR static uint32_t s_note_ok;
RTC_NOINIT_ATTR static char s_note[48];

static const char *const NS[3] = { "tank", "frame", "adv" };   /* what travels (sd_backup.h) */
#define NS_N 3
#define NS_ADV 2

void sd_backup_request(int op) {
    s_req = SDB_MAGIC ^ (uint32_t)op; s_req_check = ~s_req;
    ESP_LOGI(TAG, "restarting to %s the card", op == SDB_IMPORT ? "import from" : "export to");
    vTaskDelay(pdMS_TO_TICKS(150));
    esp_restart();
}
const char *sd_backup_note(void) { return s_note_ok == SDB_NOTE_OK ? s_note : ""; }
static void note(const char *s) {
    snprintf(s_note, sizeof s_note, "%s", s); s_note_ok = SDB_NOTE_OK;
    ESP_LOGI(TAG, "%s", s);
}

/* ---- the card ---- */
static sdmmc_card_t *s_card;
#if defined(TANK_WIDE_1024)
#define SD_CLK 43
#define SD_CMD 44
#define SD_D0  39
static esp_ldo_channel_handle_t s_ldo;
/* a board reset mid-read leaves the card holding D0 and the host's first clock update jams (ArtShow's lesson on this
   board): clocks by hand to end a block, then CMD0, which a card takes in any state */
static void sd_unstick(void) {
    const gpio_config_t out = { .pin_bit_mask = BIT64(SD_CLK) | BIT64(SD_CMD), .mode = GPIO_MODE_OUTPUT };
    const gpio_config_t in = { .pin_bit_mask = BIT64(SD_D0), .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE };
    gpio_config(&out); gpio_config(&in);
    gpio_set_level(SD_CMD, 1); gpio_set_level(SD_CLK, 0);
    static const uint8_t cmd0[6] = { 0x40, 0x00, 0x00, 0x00, 0x00, 0x95 };
    for (int i = 0; i < 2000 + 48 + 80; i++) {
        if (i >= 2000 && i < 2000 + 48) { const int b = i - 2000; gpio_set_level(SD_CMD, (cmd0[b / 8] >> (7 - b % 8)) & 1); }
        else gpio_set_level(SD_CMD, 1);
        esp_rom_delay_us(2); gpio_set_level(SD_CLK, 1); esp_rom_delay_us(2); gpio_set_level(SD_CLK, 0);
    }
    gpio_reset_pin(SD_CLK); gpio_reset_pin(SD_CMD); gpio_reset_pin(SD_D0);
}
#else
#define SD_CS   10
#define SD_SCK  12
#define SD_MISO 13
#define SD_MOSI 11
#define SD_SPI  SPI2_HOST
static bool s_bus;
#endif
static bool card_mount(void) {
    const esp_vfs_fat_sdmmc_mount_config_t mc = { .format_if_mount_failed = false, .max_files = 3, .allocation_unit_size = 16 * 1024 };
    esp_err_t e;
#if defined(TANK_WIDE_1024)
    const esp_ldo_channel_config_t lc = { .chan_id = 4, .voltage_mv = 3300 };
    if (esp_ldo_acquire_channel(&lc, &s_ldo) != ESP_OK) s_ldo = NULL;
    sd_unstick();
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;                 /* (the P4's default is slot 1: esp_hosted's) */
    host.max_freq_khz = SDMMC_FREQ_DEFAULT;
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
#if ESP_IDF_VERSION_MAJOR >= 6                   /* (IDF 6 takes slot 0's own pins by name - ArtShow's way on this board) */
    slot.clk = SD_CLK; slot.cmd = SD_CMD; slot.d0 = SD_D0;
    slot.d1 = slot.d2 = slot.d3 = GPIO_NUM_NC;     /* (40..42 are the touch's and the panel's) */
#else                                            /* 5.4: slot 0 is its dedicated IOs only - every pin left unset (0) says so; naming
                                                    three and NC for the rest is "the GPIO matrix" and refused (the bench, 11-28).
                                                    At width 1 only CLK / CMD / D0 are taken: 40..42 stay the touch's and the panel's */
    slot.clk = slot.cmd = slot.d0 = slot.d1 = slot.d2 = slot.d3 = slot.d4 = slot.d5 = slot.d6 = slot.d7 = 0;
#endif
    slot.width = 1;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    e = esp_vfs_fat_sdmmc_mount(MOUNT, &host, &slot, &mc, &s_card);
#else
    const spi_bus_config_t bus = { .mosi_io_num = SD_MOSI, .miso_io_num = SD_MISO, .sclk_io_num = SD_SCK,
                                   .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = SECT };
    e = spi_bus_initialize(SD_SPI, &bus, SDSPI_DEFAULT_DMA);
    s_bus = e == ESP_OK;
    if (s_bus) {
        sdmmc_host_t host = SDSPI_HOST_DEFAULT();
        host.slot = SD_SPI;
        host.max_freq_khz = 10000;                 /* (Freenove's own sketch: 10 MHz) */
        sdspi_device_config_t dev = SDSPI_DEVICE_CONFIG_DEFAULT();
        dev.gpio_cs = SD_CS; dev.host_id = SD_SPI;
        e = esp_vfs_fat_sdspi_mount(MOUNT, &host, &dev, &mc, &s_card);
    }
#endif
    if (e != ESP_OK) { ESP_LOGW(TAG, "no card (%s)", esp_err_to_name(e)); s_card = NULL; }
    else ESP_LOGI(TAG, "card up: %s, %llu MB", s_card->cid.name, (unsigned long long)s_card->csd.capacity * s_card->csd.sector_size / (1024 * 1024));
    return s_card != NULL;
}
static void card_unmount(void) {
    if (s_card) esp_vfs_fat_sdcard_unmount(MOUNT, s_card);
    s_card = NULL;
#if defined(TANK_WIDE_1024)
    if (s_ldo) esp_ldo_release_channel(s_ldo);
    s_ldo = NULL;
#else
    if (s_bus) spi_bus_free(SD_SPI);
    s_bus = false;
#endif
}

/* ---- little-endian fields ---- */
static void put16(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; }
static void put32(uint8_t *p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }
static uint32_t get16(const uint8_t *p) { return p[0] | p[1] << 8; }
static uint32_t get32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

/* ---- what travels ---- */
static const esp_partition_t *shelf_part(void) {
    return esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "storage");
}
static size_t shelf_size(const esp_partition_t *p) { return p && p->size > SHELF_BASE ? p->size - SHELF_BASE : 0; }
static bool key_travels(const char *ns, const char *key) {
    if (!strcmp(ns, "tank") && !strncmp(key, "net", 3)) return false;   /* the network's state (netok, netlag, netwhy): the board's own */
    return strcmp(key, "ssid") && strcmp(key, "pass");                  /* (never a network, wherever it might be) */
}
static bool blank(const uint8_t *b, size_t n) { for (size_t i = 0; i < n; i++) if (b[i] != 0xff) return false; return true; }

/* one value of an NVS entry, read into *buf (malloc'd): its length, or -1 */
static int nvs_value(nvs_handle_t h, const nvs_entry_info_t *in, uint8_t **buf) {
    size_t n = 0; *buf = NULL;
    switch (in->type) {
    case NVS_TYPE_U8:  case NVS_TYPE_I8:  n = 1; break;
    case NVS_TYPE_U16: case NVS_TYPE_I16: n = 2; break;
    case NVS_TYPE_U32: case NVS_TYPE_I32: n = 4; break;
    case NVS_TYPE_U64: case NVS_TYPE_I64: n = 8; break;
    case NVS_TYPE_STR:  if (nvs_get_str(h, in->key, NULL, &n) != ESP_OK) return -1; break;
    case NVS_TYPE_BLOB: if (nvs_get_blob(h, in->key, NULL, &n) != ESP_OK) return -1; break;
    default: return -1;
    }
    if (n > VAL_MAX || !(*buf = malloc(n ? n : 1))) return -1;
    esp_err_t e;
    switch (in->type) {
    case NVS_TYPE_U8:  e = nvs_get_u8(h, in->key, (uint8_t *)*buf); break;
    case NVS_TYPE_I8:  e = nvs_get_i8(h, in->key, (int8_t *)*buf); break;
    case NVS_TYPE_U16: { uint16_t v; e = nvs_get_u16(h, in->key, &v); put16(*buf, v); break; }
    case NVS_TYPE_I16: { int16_t v;  e = nvs_get_i16(h, in->key, &v); put16(*buf, (uint16_t)v); break; }
    case NVS_TYPE_U32: { uint32_t v; e = nvs_get_u32(h, in->key, &v); put32(*buf, v); break; }
    case NVS_TYPE_I32: { int32_t v;  e = nvs_get_i32(h, in->key, &v); put32(*buf, (uint32_t)v); break; }
    case NVS_TYPE_U64: { uint64_t v; e = nvs_get_u64(h, in->key, &v); put32(*buf, (uint32_t)v); put32(*buf + 4, (uint32_t)(v >> 32)); break; }
    case NVS_TYPE_I64: { int64_t v;  e = nvs_get_i64(h, in->key, &v); put32(*buf, (uint32_t)v); put32(*buf + 4, (uint32_t)((uint64_t)v >> 32)); break; }
    case NVS_TYPE_STR:  e = nvs_get_str(h, in->key, (char *)*buf, &n); break;
    default:            e = nvs_get_blob(h, in->key, *buf, &n); break;
    }
    if (e != ESP_OK) { free(*buf); *buf = NULL; return -1; }
    return (int)n;
}
static esp_err_t nvs_put(nvs_handle_t h, int type, const char *key, const uint8_t *v, uint32_t n) {
    switch (type) {
    case NVS_TYPE_U8:  return n == 1 ? nvs_set_u8(h, key, v[0]) : ESP_ERR_INVALID_SIZE;
    case NVS_TYPE_I8:  return n == 1 ? nvs_set_i8(h, key, (int8_t)v[0]) : ESP_ERR_INVALID_SIZE;
    case NVS_TYPE_U16: return n == 2 ? nvs_set_u16(h, key, (uint16_t)get16(v)) : ESP_ERR_INVALID_SIZE;
    case NVS_TYPE_I16: return n == 2 ? nvs_set_i16(h, key, (int16_t)get16(v)) : ESP_ERR_INVALID_SIZE;
    case NVS_TYPE_U32: return n == 4 ? nvs_set_u32(h, key, get32(v)) : ESP_ERR_INVALID_SIZE;
    case NVS_TYPE_I32: return n == 4 ? nvs_set_i32(h, key, (int32_t)get32(v)) : ESP_ERR_INVALID_SIZE;
    case NVS_TYPE_U64: return n == 8 ? nvs_set_u64(h, key, get32(v) | (uint64_t)get32(v + 4) << 32) : ESP_ERR_INVALID_SIZE;
    case NVS_TYPE_I64: return n == 8 ? nvs_set_i64(h, key, (int64_t)(get32(v) | (uint64_t)get32(v + 4) << 32)) : ESP_ERR_INVALID_SIZE;
    case NVS_TYPE_STR: return n >= 1 && v[n - 1] == 0 ? nvs_set_str(h, key, (const char *)v) : ESP_ERR_INVALID_ARG;
    case NVS_TYPE_BLOB: return nvs_set_blob(h, key, v, n);
    default: return ESP_ERR_INVALID_ARG;
    }
}

/* ---- export: the board as it is, to path (through tmp: a card pulled mid-write never leaves half a file under the name) ---- */
typedef struct { FILE *f; uint32_t crc, len; bool bad; } wr_t;
static void wr(wr_t *w, const void *p, size_t n) {
    if (w->bad || !n) return;
    if (fwrite(p, 1, n, w->f) != n) { w->bad = true; return; }
    w->crc = esp_rom_crc32_le(w->crc, p, n); w->len += n;
}
static bool export_to(const char *path, const char *tmp, uint32_t *keys_out, uint32_t *sect_out, uint32_t *bytes_out) {
    const esp_partition_t *sp = shelf_part();
    const size_t ss = shelf_size(sp);
    uint8_t *sec = heap_caps_malloc(SECT, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    FILE *f = sec ? fopen(tmp, "wb") : NULL;
    if (!f) { free(sec); ESP_LOGE(TAG, "export: cannot write %s", tmp); return false; }
    uint8_t hdr[HDR_SIZE] = { 0 };
    wr_t w = { .f = f };
    if (fwrite(hdr, 1, HDR_SIZE, f) != HDR_SIZE) w.bad = true;   /* (the real one at the end) */
    uint32_t keys = 0, sects = 0;
    for (int i = 0; i < NS_N && !w.bad; i++) {
        nvs_handle_t h;
        if (nvs_open(NS[i], NVS_READONLY, &h) != ESP_OK) continue;    /* (a namespace never written: nothing of it) */
        nvs_iterator_t it = NULL;
        esp_err_t e = nvs_entry_find(NVS_DEFAULT_PART_NAME, NS[i], NVS_TYPE_ANY, &it);
        while (e == ESP_OK && !w.bad) {
            nvs_entry_info_t in; nvs_entry_info(it, &in);
            uint8_t *v; int n;
            if (key_travels(NS[i], in.key) && (n = nvs_value(h, &in, &v)) >= 0) {
                uint8_t rh[8] = { (uint8_t)in.type, (uint8_t)strlen(NS[i]), (uint8_t)strlen(in.key), 0 };
                put32(rh + 4, (uint32_t)n);
                wr(&w, rh, 8); wr(&w, NS[i], rh[1]); wr(&w, in.key, rh[2]); wr(&w, v, n);
                free(v); keys++;
            } else if (key_travels(NS[i], in.key)) ESP_LOGW(TAG, "export: %s/%s unreadable - left out", NS[i], in.key);
            e = nvs_entry_next(&it);
        }
        nvs_release_iterator(it);
        nvs_close(h);
    }
    for (uint32_t off = 0; off < ss && !w.bad; off += SECT) {
        if (esp_partition_read(sp, SHELF_BASE + off, sec, SECT) != ESP_OK) { w.bad = true; break; }
        if (blank(sec, SECT)) continue;
        uint8_t o[4]; put32(o, off);
        wr(&w, o, 4); wr(&w, sec, SECT); sects++;
        if ((sects & 15) == 0) vTaskDelay(1);
    }
    memcpy(hdr, "PTSD", 4); put16(hdr + 4, FILE_VER); put16(hdr + 6, HDR_SIZE); put16(hdr + 8, TANK_W); put16(hdr + 10, TANK_H);
    put32(hdr + 12, keys); put32(hdr + 16, sects); put32(hdr + 20, w.len); put32(hdr + 24, w.crc);
    if (!w.bad && (fseek(f, 0, SEEK_SET) != 0 || fwrite(hdr, 1, HDR_SIZE, f) != HDR_SIZE || fflush(f) != 0 || fsync(fileno(f)) != 0)) w.bad = true;
    if (fclose(f) != 0) w.bad = true;
    free(sec);
    if (w.bad) { unlink(tmp); ESP_LOGE(TAG, "export: the write to the card failed"); return false; }
    unlink(path);
    if (rename(tmp, path) != 0) { ESP_LOGE(TAG, "export: cannot name it %s", path); return false; }
    ESP_LOGI(TAG, "export: %s - %lu keys, %lu shelf sectors, %lu bytes", path, (unsigned long)keys, (unsigned long)sects, (unsigned long)(w.len + HDR_SIZE));
    if (keys_out) *keys_out = keys;
    if (sect_out) *sect_out = sects;
    if (bytes_out) *bytes_out = w.len + HDR_SIZE;
    return true;
}

/* ---- import ---- */
typedef enum { IMP_OK = 0, IMP_NOFILE, IMP_DAMAGED, IMP_OTHER_BOARD, IMP_WRITE } imp_t;
typedef struct { uint32_t keys, sects, len, crc; bool same_world; } hdr_t;
static imp_t read_hdr(FILE *f, hdr_t *h) {
    uint8_t b[HDR_SIZE];
    if (fread(b, 1, HDR_SIZE, f) != HDR_SIZE || memcmp(b, "PTSD", 4) || get16(b + 4) != FILE_VER || get16(b + 6) != HDR_SIZE) return IMP_DAMAGED;
    h->same_world = get16(b + 8) == TANK_W && get16(b + 10) == TANK_H;
    h->keys = get32(b + 12); h->sects = get32(b + 16); h->len = get32(b + 20); h->crc = get32(b + 24);
    return IMP_OK;
}
/* walk the body: check (apply false) - every record in bounds, the CRC - or write it (apply true; NVS's namespaces
   already erased, h[] open). buf: VAL_MAX + SECT bytes (a sector read back into its second 4 KB) */
static imp_t walk(FILE *f, const hdr_t *hd, bool apply, nvs_handle_t *h, const esp_partition_t *sp, size_t ss, uint8_t *buf, uint8_t *seen,
                  uint32_t *same, uint32_t *wrote) {
    if (fseek(f, HDR_SIZE, SEEK_SET) != 0) return IMP_DAMAGED;
    uint32_t crc = 0, len = 0;
    #define RD(p, n) do { if ((n) && fread((p), 1, (n), f) != (size_t)(n)) return IMP_DAMAGED; crc = esp_rom_crc32_le(crc, (const uint8_t *)(p), (n)); len += (n); } while (0)
    for (uint32_t k = 0; k < hd->keys; k++) {
        uint8_t rh[8]; char ns[16], key[16];
        RD(rh, 8);
        const uint32_t nl = rh[1], kl = rh[2], vl = get32(rh + 4);
        if (nl == 0 || nl > 15 || kl == 0 || kl > 15 || vl > VAL_MAX) return IMP_DAMAGED;
        RD(ns, nl); ns[nl] = 0; RD(key, kl); key[kl] = 0; RD(buf, vl);
        int i = 0; while (i < NS_N && strcmp(ns, NS[i])) i++;
        if (i == NS_N) return IMP_DAMAGED;                       /* (only what an export writes is ever read back) */
        if (apply && key_travels(ns, key) && (i != NS_ADV || hd->same_world)) {
            esp_err_t e = nvs_put(h[i], rh[0], key, buf, vl);
            if (e != ESP_OK) { ESP_LOGE(TAG, "import: %s/%s: %s", ns, key, esp_err_to_name(e)); return IMP_WRITE; }
        }
    }
    for (uint32_t s = 0; s < hd->sects; s++) {
        uint8_t o[4]; RD(o, 4);
        const uint32_t off = get32(o);
        if (off % SECT || off >= ss) return IMP_DAMAGED;
        RD(buf, SECT);
        if (apply) {                                         /* a sector the flash already holds as the file has it: left alone (a
                                                                re-import on the same board writes next to nothing; the flash wears less) */
            uint8_t *cur = buf + SECT;
            if (esp_partition_read(sp, SHELF_BASE + off, cur, SECT) == ESP_OK && !memcmp(cur, buf, SECT)) { (*same)++; continue; }
            if (esp_partition_erase_range(sp, SHELF_BASE + off, SECT) != ESP_OK || esp_partition_write(sp, SHELF_BASE + off, buf, SECT) != ESP_OK) return IMP_WRITE;
            (*wrote)++;
            if ((s & 15) == 0) vTaskDelay(1);
        } else seen[off / SECT] = 1;
    }
    #undef RD
    if (!apply && (len != hd->len || crc != hd->crc)) return IMP_DAMAGED;
    return IMP_OK;
}
static imp_t import_from(const char *path, bool check_only) {
    FILE *f = fopen(path, "rb");
    if (!f) return IMP_NOFILE;
    const esp_partition_t *sp = shelf_part();
    const size_t ss = shelf_size(sp);
    uint8_t *buf = heap_caps_malloc(VAL_MAX + SECT, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!buf) buf = heap_caps_malloc(VAL_MAX + SECT, MALLOC_CAP_8BIT);
    uint8_t *seen = calloc(ss / SECT + 1, 1);
    hdr_t hd; imp_t r = buf && seen ? read_hdr(f, &hd) : IMP_WRITE;
    if (r == IMP_OK && !hd.same_world) r = IMP_OTHER_BOARD;
    uint32_t same = 0, wrote = 0, cleared = 0;
    if (r == IMP_OK) r = walk(f, &hd, false, NULL, sp, ss, buf, seen, &same, &wrote);   /* the whole file checked before anything is written */
    if (r == IMP_OK && !check_only) {
        nvs_handle_t h[NS_N] = { 0 };
        for (int i = 0; i < NS_N && r == IMP_OK; i++)
            if (nvs_open(NS[i], NVS_READWRITE, &h[i]) != ESP_OK) r = IMP_WRITE;
        /* what is the board's own in "tank" (the net* keys) stays: erase the rest key by key, the other two namespaces whole */
        for (int i = 0; i < NS_N && r == IMP_OK; i++) {
            if (i != 0) { if (nvs_erase_all(h[i]) != ESP_OK) r = IMP_WRITE; continue; }
            nvs_iterator_t it = NULL; char (*keys)[16] = NULL; int nk = 0, cap = 0;
            esp_err_t e = nvs_entry_find(NVS_DEFAULT_PART_NAME, NS[i], NVS_TYPE_ANY, &it);
            while (e == ESP_OK && r == IMP_OK) {
                nvs_entry_info_t in; nvs_entry_info(it, &in);
                if (key_travels(NS[i], in.key)) {
                    if (nk == cap) { void *g = realloc(keys, (size_t)(cap = cap ? 2 * cap : 64) * 16); if (!g) { r = IMP_WRITE; break; } keys = g; }
                    snprintf(keys[nk++], 16, "%s", in.key);
                }
                e = nvs_entry_next(&it);
            }
            nvs_release_iterator(it);   /* (the keys erased after the walk: never under a live iterator) */
            for (int k = 0; k < nk && r == IMP_OK; k++) if (nvs_erase_key(h[i], keys[k]) != ESP_OK) r = IMP_WRITE;
            free(keys);
        }
        if (r == IMP_OK) r = walk(f, &hd, true, h, sp, ss, buf, seen, &same, &wrote);
        for (uint32_t off = 0; r == IMP_OK && off < ss; off += SECT) {   /* the shelf's sectors the file has none of: blank, as on the board it came from */
            if (seen[off / SECT]) continue;
            if (esp_partition_read(sp, SHELF_BASE + off, buf, SECT) != ESP_OK) { r = IMP_WRITE; break; }
            if (!blank(buf, SECT)) { if (esp_partition_erase_range(sp, SHELF_BASE + off, SECT) != ESP_OK) r = IMP_WRITE; else cleared++; }
        }
        for (int i = 0; i < NS_N; i++) if (h[i]) { if (r == IMP_OK && nvs_commit(h[i]) != ESP_OK) r = IMP_WRITE; nvs_close(h[i]); }
    }
    if (!check_only && r == IMP_OK) ESP_LOGI(TAG, "import: %s - %lu keys; shelf sectors: %lu written, %lu already as the file, %lu cleared",
                                             path, (unsigned long)hd.keys, (unsigned long)wrote, (unsigned long)same, (unsigned long)cleared);
    free(buf); free(seen); fclose(f);
    return r;
}

/* ---- the boot's visit ---- */
static void do_export(void) {
    uint32_t keys, sects, bytes; char s[48];
    mkdir(DIR_PATH, 0777);
    if (!export_to(FILE_PATH, TMP_PATH, &keys, &sects, &bytes)) { note("EXPORT FAILED: CARD FULL OR LOCKED?"); return; }
    snprintf(s, sizeof s, "EXPORTED TO CARD (%lu KB)", (unsigned long)((bytes + 1023) / 1024));
    note(s);
}
static void do_import(void) {
    imp_t r = import_from(FILE_PATH, true);
    if (r == IMP_NOFILE) { note("NO PTANK/TANK.PTB ON THE CARD"); return; }
    if (r == IMP_OTHER_BOARD) { note("THE CARD'S FILE IS ANOTHER BOARD'S"); return; }
    if (r != IMP_OK) { note("THE CARD'S FILE IS DAMAGED"); return; }
    if (!export_to(BEFORE_PATH, BEFORE_TMP, NULL, NULL, NULL)) { note("IMPORT STOPPED: NO ROOM FOR A COPY"); return; }   /* (nothing written yet) */
    r = import_from(FILE_PATH, false);
    if (r == IMP_OK) { note("IMPORTED FROM CARD"); return; }
    ESP_LOGE(TAG, "import: failed half way (%d) - putting the board back from %s", r, BEFORE_PATH);
    r = import_from(BEFORE_PATH, false);
    note(r == IMP_OK ? "IMPORT FAILED: THE BOARD IS AS IT WAS" : "IMPORT FAILED: PTANK/BEFORE.PTB KEPT");
}
void sd_backup_boot(void) {
    if (s_note_ok != SDB_NOTE_OK) s_note[0] = 0;                 /* (a power-on: RTC memory is noise) */
    const uint32_t q = s_req;
    const bool asked = s_req_check == ~q && (q == (SDB_MAGIC ^ SDB_EXPORT) || q == (SDB_MAGIC ^ SDB_IMPORT));
    s_req = s_req_check = 0;
    if (!asked) return;
    const int op = (int)(q ^ SDB_MAGIC);
    ESP_LOGI(TAG, "the SD CARD page asked to %s", op == SDB_IMPORT ? "import" : "export");
    if (!card_mount()) { note("NO CARD FOUND"); card_unmount(); return; }
    if (op == SDB_EXPORT) do_export(); else do_import();
    card_unmount();
}
