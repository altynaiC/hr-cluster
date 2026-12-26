#include "nav_map.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "miniz.h"

#include "nav_client.h"

static const char *TAG = "nav_map";

/* Same limits / classes as the BikeHud firmware (board.h / MapVec.kt). */
#define VEC_MAX_PTS      20000
#define VEC_MAX_ROADS    3800
#define VEC_MAX_LABELS   48
#define VEC_MAX_POIS     240
#define VEC_LABEL_CHARS  25
#define VEC_MAX_RAW      (200 * 1024)
#define VEC_MAX_Z        (160 * 1024)

#define CLS_MINOR        0
#define CLS_STREET       1
#define CLS_MAJOR        2
#define CLS_ROUTE        3
#define CLS_CYCLE        4
#define CLS_RAIL         5
#define CLS_PATH         6
#define CLS_HIGHWAY      7
#define CLS_BUILDING     10
#define CLS_PARK         11
#define CLS_WATER        12
#define CLS_BLOCK        13
#define CLS_STREAM       15
#define CLS_WOOD         16
#define CLS_GRASS        17
#define CLS_CLIMB        18
#define CLS_DESCEND      19
#define CLS_LABEL        20
#define CLS_POI          21
#define CLS_BUILDING_H   22
#define CLS_TERRAIN      23

#define POI_LIGHT        1
#define POI_CAMERA       2
#define POI_LIMIT        3
#define POI_TYPES        17

#define TERRAIN_BYTES    (4 + 49 * 49 * 2)

enum {
    FRAME_OK = 0,
    FRAME_CRC = 1,
    FRAME_INFLATE = 2,
    FRAME_PARSE = 3,
    FRAME_SIZE = 4,
    FRAME_GAP = 5,
    FRAME_BUSY = 6,
};

typedef struct {
    int16_t e;
    int16_t n;
} vec_pt_t;

typedef struct {
    uint8_t cls;
    uint8_t n;
    uint8_t h;
    uint16_t begin;
} vec_road_t;

typedef struct {
    int16_t e;
    int16_t n;
    char name[VEC_LABEL_CHARS];
} vec_label_t;

typedef struct {
    int16_t e;
    int16_t n;
    uint8_t type;
    uint8_t value;
    uint8_t flags;
    char name[VEC_LABEL_CHARS];
} vec_poi_t;

typedef struct {
    vec_pt_t pts[VEC_MAX_PTS];
    vec_road_t roads[VEC_MAX_ROADS];
    vec_label_t labels[VEC_MAX_LABELS];
    vec_poi_t pois[VEC_MAX_POIS];
    int npt;
    int nroad;
    int nlabel;
    int npoi;
    double lat;
    double lng;
    uint32_t seq;
    bool ok;
} vec_geom_t;

static struct {
    SemaphoreHandle_t mu;
    bool have_meta;
    uint16_t frame_id;
    double meta_lat, meta_lng;
    uint32_t raw_len, z_len, crc, filled;
    bool corrupt;
    int64_t meta_us;

    volatile bool busy;
    uint16_t job_id;
    double job_lat, job_lng;
    uint32_t job_raw, job_z;
    int64_t job_us;

    vec_geom_t *live;
    uint32_t version;
    uint32_t frames;
    uint32_t last_bytes;
    uint32_t last_ms;
    bool ready;
} s;

static vec_geom_t *s_scratch;
static uint8_t *s_zbuf;
static uint8_t *s_raw;
static SemaphoreHandle_t s_job_sem;
static SemaphoreHandle_t s_draw_mu;

static void *psram_calloc(size_t n)
{
    void *p = heap_caps_calloc(1, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (p == NULL) {
        p = heap_caps_calloc(1, n, MALLOC_CAP_8BIT);
    }
    return p;
}

static uint16_t rd_u16(const uint8_t *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd_u24(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
}

static uint32_t rd_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

/* --- map packet parser ------------------------------------------------ */

typedef struct {
    const uint8_t *p;
    uint32_t len;
    uint32_t i;
    bool bad;
} reader_t;

static uint8_t rd_byte(reader_t *r)
{
    if (r->i >= r->len) {
        r->bad = true;
        return 0;
    }
    return r->p[r->i++];
}

static int32_t rd_zz(reader_t *r)
{
    uint32_t v = 0;
    int shift = 0;
    while (true) {
        if (r->i >= r->len || shift > 28) {
            r->bad = true;
            return 0;
        }
        uint8_t b = r->p[r->i++];
        v |= (uint32_t)(b & 0x7f) << shift;
        if ((b & 0x80) == 0) {
            break;
        }
        shift += 7;
    }
    return (int32_t)(v >> 1) ^ -(int32_t)(v & 1);
}

static int16_t clamp16(int32_t v)
{
    if (v > 32767) return 32767;
    if (v < -32767) return -32767;
    return (int16_t)v;
}

static void rd_name(reader_t *r, char *out)
{
    uint8_t n = rd_byte(r);
    if (r->bad || r->i + n > r->len) {
        r->bad = true;
        out[0] = 0;
        return;
    }
    uint8_t keep = n < VEC_LABEL_CHARS - 1 ? n : VEC_LABEL_CHARS - 1;
    while (keep > 0 && keep < n && (r->p[r->i + keep] & 0xC0) == 0x80) {
        keep--;
    }
    memcpy(out, r->p + r->i, keep);
    out[keep] = 0;
    r->i += n;
}

static bool parse_geom(vec_geom_t *g, const uint8_t *buf, uint32_t len)
{
    reader_t r = { buf, len, 0, false };
    int npt = 0;
    int nroad = 0;
    int nlabel = 0;
    int npoi = 0;
    while (r.i < r.len && !r.bad) {
        uint8_t cls = rd_byte(&r);
        if (cls == CLS_TERRAIN) {
            if (r.len - r.i != TERRAIN_BYTES) return false;
            r.i += TERRAIN_BYTES;
            continue;
        }
        if (cls == CLS_LABEL) {
            int32_t e = rd_zz(&r);
            int32_t n = rd_zz(&r);
            char name[VEC_LABEL_CHARS];
            rd_name(&r, name);
            if (!r.bad && nlabel < VEC_MAX_LABELS && name[0] != 0) {
                vec_label_t *lab = &g->labels[nlabel++];
                lab->e = clamp16(e);
                lab->n = clamp16(n);
                memcpy(lab->name, name, sizeof(name));
            }
            continue;
        }
        if (cls == CLS_POI) {
            uint8_t type = rd_byte(&r);
            int32_t e = rd_zz(&r);
            int32_t n = rd_zz(&r);
            uint8_t value = rd_byte(&r);
            uint8_t flags = rd_byte(&r);
            char name[VEC_LABEL_CHARS];
            rd_name(&r, name);
            if (!r.bad && npoi < VEC_MAX_POIS && type > 0 && type < POI_TYPES) {
                vec_poi_t *poi = &g->pois[npoi++];
                poi->e = clamp16(e);
                poi->n = clamp16(n);
                poi->type = type;
                poi->value = value;
                poi->flags = flags;
                memcpy(poi->name, name, sizeof(name));
            }
            continue;
        }
        uint8_t h = 0;
        if (cls == CLS_BUILDING_H) {
            h = rd_byte(&r);
            cls = CLS_BUILDING;
        } else if (cls >= CLS_LABEL) {
            return false;
        }
        uint8_t n = rd_byte(&r);
        if (r.bad || n < 2) {
            return false;
        }
        bool keep = npt + n <= VEC_MAX_PTS && nroad < VEC_MAX_ROADS;
        int32_t x = 0;
        int32_t y = 0;
        uint16_t begin = (uint16_t)npt;
        for (int k = 0; k < n; k++) {
            x += rd_zz(&r);
            y += rd_zz(&r);
            if (keep) {
                g->pts[npt].e = clamp16(x);
                g->pts[npt].n = clamp16(y);
                npt++;
            }
        }
        if (r.bad) {
            return false;
        }
        if (keep) {
            g->roads[nroad].cls = cls;
            g->roads[nroad].n = n;
            g->roads[nroad].begin = begin;
            g->roads[nroad].h = h;
            nroad++;
        }
    }
    if (r.bad || (nroad == 0 && nlabel == 0 && npoi == 0)) {
        return false;
    }
    g->npt = npt;
    g->nroad = nroad;
    g->nlabel = nlabel;
    g->npoi = npoi;
    g->ok = true;
    return true;
}

/* --- decode worker ---------------------------------------------------- */

static void nav_map_worker(void *arg)
{
    (void)arg;
    while (true) {
        xSemaphoreTake(s_job_sem, portMAX_DELAY);
        int64_t t0 = esp_timer_get_time();
        uint8_t status = FRAME_OK;
        size_t out = tinfl_decompress_mem_to_mem(s_raw, VEC_MAX_RAW, s_zbuf, s.job_z,
                                                 TINFL_FLAG_PARSE_ZLIB_HEADER);
        if (out == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED || out != s.job_raw) {
            ESP_LOGW(TAG, "inflate failed %u/%lu", (unsigned)out, (unsigned long)s.job_raw);
            status = FRAME_INFLATE;
        }
        if (status == FRAME_OK) {
            memset(s_scratch, 0, sizeof(*s_scratch));
            s_scratch->lat = s.job_lat;
            s_scratch->lng = s.job_lng;
            if (!parse_geom(s_scratch, s_raw, (uint32_t)out)) {
                ESP_LOGW(TAG, "parse failed");
                status = FRAME_PARSE;
            }
        }
        int roads = 0;
        int pois = 0;
        if (status == FRAME_OK) {
            xSemaphoreTake(s_draw_mu, portMAX_DELAY);
            xSemaphoreTake(s.mu, portMAX_DELAY);
            vec_geom_t *tmp = s.live;
            s.live = s_scratch;
            s_scratch = tmp;
            s.version++;
            s.live->seq = s.version;
            s.frames++;
            s.last_bytes = s.job_z;
            s.last_ms = (uint32_t)((esp_timer_get_time() - s.job_us) / 1000);
            roads = s.live->nroad;
            pois = s.live->npoi;
            int npt = s.live->npt;
            int nlabel = s.live->nlabel;
            xSemaphoreGive(s.mu);
            xSemaphoreGive(s_draw_mu);
            ESP_LOGI(TAG, "map #%u %u->%u B roads=%d pts=%d pois=%d labels=%d parse=%lldms",
                     (unsigned)s.job_id, (unsigned)s.job_z, (unsigned)s.job_raw, roads, npt, pois,
                     nlabel, (long long)((esp_timer_get_time() - t0) / 1000));
        }
        s.busy = false;
        nav_client_send_frame_ack(s.job_id, status, (uint16_t)roads, (uint16_t)pois);
    }
}

void nav_map_init(void)
{
    if (s.ready) return;
    memset(&s, 0, sizeof(s));
    s.mu = xSemaphoreCreateMutex();
    s_draw_mu = xSemaphoreCreateMutex();
    s_job_sem = xSemaphoreCreateBinary();
    s_zbuf = psram_calloc(VEC_MAX_Z);
    s_raw = psram_calloc(VEC_MAX_RAW);
    s_scratch = psram_calloc(sizeof(vec_geom_t));
    s.live = psram_calloc(sizeof(vec_geom_t));
    if (!s.mu || !s_draw_mu || !s_job_sem || !s_zbuf || !s_raw || !s_scratch || !s.live) {
        ESP_LOGE(TAG, "map buffer alloc failed");
        return;
    }
    s.ready = true;
    /* tinfl_decompress_mem_to_mem() (ROM) keeps a large decompression state on
     * the stack (>10 KB): the worker needs ~20 KB like the reference firmware,
     * otherwise the task hits its stack guard and panics with a store fault. */
    xTaskCreate(nav_map_worker, "nav_map", 20480, NULL, 3, NULL);
    ESP_LOGI(TAG, "map decoder ready (z=%uK raw=%uK geom=%uK x2)", VEC_MAX_Z / 1024,
             VEC_MAX_RAW / 1024, (unsigned)(sizeof(vec_geom_t) / 1024));
}

/* --- frame assembly (0x05 / 0x02 / 0x06) ------------------------------ */

static void on_meta(const uint8_t *data, uint16_t len)
{
    if (len < 24 || data[1] != 3 || s_zbuf == NULL) {
        return;
    }
    uint16_t id = rd_u16(data + 22);
    if (s.busy) {
        nav_client_send_frame_ack(id, FRAME_BUSY, 0, 0);
        s.have_meta = false;
        return;
    }
    uint32_t raw_len = rd_u32(data + 10);
    uint32_t z_len = rd_u32(data + 14);
    if (z_len < 8 || z_len > VEC_MAX_Z || raw_len < 4 || raw_len > VEC_MAX_RAW) {
        ESP_LOGW(TAG, "reject frame %lu/%lu", (unsigned long)z_len, (unsigned long)raw_len);
        nav_client_send_frame_ack(id, FRAME_SIZE, 0, 0);
        s.have_meta = false;
        return;
    }
    s.have_meta = true;
    s.frame_id = id;
    s.meta_lat = (int32_t)rd_u32(data + 2) / 1e7;
    s.meta_lng = (int32_t)rd_u32(data + 6) / 1e7;
    s.raw_len = raw_len;
    s.z_len = z_len;
    s.crc = rd_u32(data + 18);
    s.filled = 0;
    s.corrupt = false;
    s.meta_us = esp_timer_get_time();
}

static void on_chunk(const uint8_t *data, uint16_t len)
{
    if (len < 5 || !s.have_meta || s.busy) {
        return;
    }
    uint32_t offset = rd_u24(data + 1);
    uint16_t n = (uint16_t)(len - 4);
    if (s.corrupt) {
        return;
    }
    if (offset != s.filled || offset + n > s.z_len) {
        ESP_LOGW(TAG, "chunk gap at %lu, want %lu", (unsigned long)offset,
                 (unsigned long)s.filled);
        s.corrupt = true;
        return;
    }
    memcpy(s_zbuf + offset, data + 4, n);
    s.filled += n;
}

static void on_commit(const uint8_t *data, uint16_t len)
{
    if (len < 3) {
        return;
    }
    uint16_t id = rd_u16(data + 1);
    if (!s.have_meta || id != s.frame_id) {
        nav_client_send_frame_ack(id, FRAME_GAP, 0, 0);
        return;
    }
    s.have_meta = false;
    if (s.corrupt || s.filled != s.z_len) {
        nav_client_send_frame_ack(id, FRAME_GAP, 0, 0);
        return;
    }
    if (esp_rom_crc32_le(0, s_zbuf, s.z_len) != s.crc) {
        ESP_LOGW(TAG, "frame crc mismatch");
        nav_client_send_frame_ack(id, FRAME_CRC, 0, 0);
        return;
    }
    s.busy = true;
    s.job_id = id;
    s.job_lat = s.meta_lat;
    s.job_lng = s.meta_lng;
    s.job_raw = s.raw_len;
    s.job_z = s.z_len;
    s.job_us = s.meta_us;
    xSemaphoreGive(s_job_sem);
}

void nav_map_on_packet(const uint8_t *data, size_t len)
{
    if (!s.ready || data == NULL || len == 0) {
        return;
    }
    xSemaphoreTake(s.mu, portMAX_DELAY);
    switch (data[0]) {
    case 0x05:
        on_meta(data, (uint16_t)len);
        break;
    case 0x02:
        on_chunk(data, (uint16_t)len);
        break;
    case 0x06:
        on_commit(data, (uint16_t)len);
        break;
    default:
        break;
    }
    xSemaphoreGive(s.mu);
}

void nav_map_info(nav_map_info_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!s.ready) return;
    if (xSemaphoreTake(s_draw_mu, pdMS_TO_TICKS(20)) != pdTRUE) return;
    const vec_geom_t *g = s.live;
    if (g != NULL && g->ok) {
        out->valid = true;
        out->lat = g->lat;
        out->lng = g->lng;
        out->version = s.version;
        out->nroad = g->nroad;
        out->npoi = g->npoi;
        out->npt = g->npt;
        out->nlabel = g->nlabel;
    }
    xSemaphoreGive(s_draw_mu);
}

/* --- software renderer ------------------------------------------------ */

#define RGB565(r, g, b) ((uint16_t)((((r) & 0xF8) << 8) | (((g) & 0xFC) << 3) | ((b) >> 3)))

typedef struct {
    uint16_t ground, block, park, tree, water, stream, building, building_edge;
    uint16_t path, minor, minor_case, street, street_case, major, major_case, highway, highway_case;
    uint16_t cycle, rail, route, route_case, walked, walked_case, climb, descend;
    uint16_t panel, panel_hi, text, text_dim, label_bg, label_text;
    bool dark;
} palette_t;

static const palette_t kDay = {
    .ground = RGB565(242, 239, 233),
    .block = RGB565(232, 227, 218),
    .park = RGB565(200, 232, 182),
    .tree = RGB565(150, 200, 130),
    .water = RGB565(160, 206, 232),
    .stream = RGB565(120, 186, 226),
    .building = RGB565(217, 208, 201),
    .building_edge = RGB565(194, 184, 176),
    .path = RGB565(214, 176, 160),
    .minor = RGB565(255, 255, 255),
    .minor_case = RGB565(208, 202, 194),
    .street = RGB565(255, 255, 255),
    .street_case = RGB565(186, 180, 172),
    .major = RGB565(252, 222, 150),
    .major_case = RGB565(206, 164, 92),
    .highway = RGB565(248, 176, 128),
    .highway_case = RGB565(196, 116, 76),
    .cycle = RGB565(70, 140, 240),
    .rail = RGB565(146, 146, 150),
    .route = RGB565(232, 36, 150),
    .route_case = RGB565(255, 255, 255),
    .walked = RGB565(168, 168, 176),
    .walked_case = RGB565(255, 255, 255),
    .climb = RGB565(227, 106, 18),
    .descend = RGB565(28, 154, 98),
    .panel = RGB565(16, 18, 26),
    .panel_hi = RGB565(255, 132, 30),
    .text = RGB565(248, 248, 250),
    .text_dim = RGB565(190, 196, 206),
    .label_bg = RGB565(255, 255, 255),
    .label_text = RGB565(40, 48, 60),
    .dark = false,
};

static const palette_t kNight = {
    .ground = RGB565(24, 26, 31),
    .block = RGB565(30, 33, 39),
    .park = RGB565(30, 50, 40),
    .tree = RGB565(40, 68, 52),
    .water = RGB565(20, 44, 70),
    .stream = RGB565(46, 92, 136),
    .building = RGB565(50, 54, 63),
    .building_edge = RGB565(78, 84, 97),
    .path = RGB565(56, 60, 68),
    .minor = RGB565(58, 62, 71),
    .minor_case = RGB565(24, 26, 31),
    .street = RGB565(80, 85, 96),
    .street_case = RGB565(30, 32, 38),
    .major = RGB565(150, 128, 92),
    .major_case = RGB565(44, 40, 34),
    .highway = RGB565(204, 148, 82),
    .highway_case = RGB565(58, 44, 30),
    .cycle = RGB565(62, 128, 196),
    .rail = RGB565(84, 88, 98),
    .route = RGB565(255, 86, 178),
    .route_case = RGB565(70, 16, 50),
    .walked = RGB565(96, 100, 110),
    .walked_case = RGB565(30, 32, 38),
    .climb = RGB565(255, 150, 60),
    .descend = RGB565(70, 210, 130),
    .panel = RGB565(6, 7, 9),
    .panel_hi = RGB565(255, 132, 30),
    .text = RGB565(242, 243, 245),
    .text_dim = RGB565(160, 166, 176),
    .label_bg = RGB565(36, 39, 46),
    .label_text = RGB565(222, 225, 230),
    .dark = true,
};

static const uint16_t kPoiColor[POI_TYPES] = {
    0,
    RGB565(30, 30, 34),
    RGB565(30, 110, 220),
    RGB565(255, 255, 255),
    RGB565(214, 38, 60),
    RGB565(40, 128, 220),
    RGB565(244, 150, 20),
    RGB565(36, 170, 96),
    RGB565(22, 160, 133),
    RGB565(52, 73, 94),
    RGB565(230, 60, 60),
    RGB565(142, 68, 173),
    RGB565(52, 152, 219),
    RGB565(230, 120, 34),
    RGB565(155, 89, 182),
    RGB565(44, 62, 80),
    RGB565(41, 128, 185),
};

typedef struct {
    uint16_t *fb;
    int w, h;
    float ve, vn;        /* viewer offset from frame centre, metres */
    float sinb, cosb;
    float scale;         /* pixels per metre */
    int cx, cy;
    const palette_t *pal;
} rctx_t;

static inline void rput(const rctx_t *c, int x, int y, uint16_t col)
{
    if ((unsigned)x < (unsigned)c->w && (unsigned)y < (unsigned)c->h) {
        c->fb[y * c->w + x] = col;
    }
}

static void rhspan(const rctx_t *c, int y, int x0, int x1, uint16_t col)
{
    if ((unsigned)y >= (unsigned)c->h) return;
    if (x0 > x1) {
        int t = x0;
        x0 = x1;
        x1 = t;
    }
    if (x1 < 0 || x0 >= c->w) return;
    if (x0 < 0) x0 = 0;
    if (x1 >= c->w) x1 = c->w - 1;
    uint16_t *row = c->fb + y * c->w;
    for (int x = x0; x <= x1; x++) {
        row[x] = col;
    }
}

static void rvspan(const rctx_t *c, int x, int y0, int y1, uint16_t col)
{
    if ((unsigned)x >= (unsigned)c->w) return;
    if (y0 > y1) {
        int t = y0;
        y0 = y1;
        y1 = t;
    }
    if (y1 < 0 || y0 >= c->h) return;
    if (y0 < 0) y0 = 0;
    if (y1 >= c->h) y1 = c->h - 1;
    uint16_t *p = c->fb + y0 * c->w + x;
    for (int y = y0; y <= y1; y++, p += c->w) {
        *p = col;
    }
}

static void rdisk(const rctx_t *c, int x, int y, int r, uint16_t col)
{
    if (r <= 0) {
        rput(c, x, y, col);
        return;
    }
    int r2 = r * r + r;
    for (int dy = -r; dy <= r; dy++) {
        int dx = 0;
        while ((dx + 1) * (dx + 1) + dy * dy <= r2) {
            dx++;
        }
        rhspan(c, y + dy, x - dx, x + dx, col);
    }
}

static int outcode(const rctx_t *c, int x, int y)
{
    int code = 0;
    if (x < -12) code |= 1;
    if (x >= c->w + 12) code |= 2;
    if (y < -12) code |= 4;
    if (y >= c->h + 12) code |= 8;
    return code;
}

static bool clip_seg(const rctx_t *c, int *x0, int *y0, int *x1, int *y1)
{
    int c0 = outcode(c, *x0, *y0);
    int c1 = outcode(c, *x1, *y1);
    for (int n = 0; n < 8; n++) {
        if ((c0 | c1) == 0) return true;
        if (c0 & c1) return false;
        int code = c0 != 0 ? c0 : c1;
        int x, y;
        if ((code & 12) && *y1 == *y0) return false;
        if ((code & 3) && *x1 == *x0) return false;
        if (code & 4) {
            y = -12;
            x = *x0 + (int)(((int32_t)(*x1 - *x0) * (y - *y0)) / (*y1 - *y0));
        } else if (code & 8) {
            y = c->h + 11;
            x = *x0 + (int)(((int32_t)(*x1 - *x0) * (y - *y0)) / (*y1 - *y0));
        } else if (code & 1) {
            x = -12;
            y = *y0 + (int)(((int32_t)(*y1 - *y0) * (x - *x0)) / (*x1 - *x0));
        } else {
            x = c->w + 11;
            y = *y0 + (int)(((int32_t)(*y1 - *y0) * (x - *x0)) / (*x1 - *x0));
        }
        if (code == c0) {
            *x0 = x;
            *y0 = y;
            c0 = outcode(c, x, y);
        } else {
            *x1 = x;
            *y1 = y;
            c1 = outcode(c, x, y);
        }
    }
    return false;
}

static void rline(const rctx_t *c, int x0, int y0, int x1, int y1, int w, uint16_t col)
{
    if (!clip_seg(c, &x0, &y0, &x1, &y1)) return;
    int dx = x1 > x0 ? x1 - x0 : x0 - x1;
    int dy = y1 > y0 ? y1 - y0 : y0 - y1;
    int sx = x0 < x1 ? 1 : -1;
    int sy = y0 < y1 ? 1 : -1;
    bool steep = dy > dx;
    int lo = 0, hi = 0;
    if (w > 1) {
        int major = steep ? dy : dx;
        float len = sqrtf((float)(dx * dx + dy * dy));
        int span = major > 0 ? (int)((float)w * len / (float)major + 0.5f) : w;
        lo = (span - 1) / 2;
        hi = span / 2;
    }
    int err = dx - dy;
    int x = x0;
    int y = y0;
    for (;;) {
        if (w <= 1) {
            rput(c, x, y, col);
        } else if (steep) {
            rhspan(c, y, x - lo, x + hi, col);
        } else {
            rvspan(c, x, y - lo, y + hi, col);
        }
        if (x == x1 && y == y1) break;
        int e2 = err << 1;
        if (e2 > -dy) {
            err -= dy;
            x += sx;
        }
        if (e2 < dx) {
            err += dx;
            y += sy;
        }
    }
    if (w >= 3) {
        rdisk(c, x0, y0, (w - 1) / 2, col);
        rdisk(c, x1, y1, (w - 1) / 2, col);
    }
}

static void fill_poly(const rctx_t *c, const int *xs, const int *ys, int n, uint16_t col)
{
    if (n < 3) return;
    int ymin = ys[0];
    int ymax = ys[0];
    for (int i = 1; i < n; i++) {
        if (ys[i] < ymin) ymin = ys[i];
        if (ys[i] > ymax) ymax = ys[i];
    }
    if (ymax < 0 || ymin >= c->h) return;
    if (ymin < 0) ymin = 0;
    if (ymax >= c->h) ymax = c->h - 1;
    int cross[256];
    for (int y = ymin; y <= ymax; y++) {
        int count = 0;
        for (int i = 0, j = n - 1; i < n; j = i++) {
            int ya = ys[j];
            int yb = ys[i];
            if (((ya <= y && yb > y) || (yb <= y && ya > y)) && count < 256) {
                cross[count++] = xs[j] + (int)(((int32_t)(xs[i] - xs[j]) * (y - ya)) / (yb - ya));
            }
        }
        for (int a = 1; a < count; a++) {
            int v = cross[a];
            int b = a - 1;
            while (b >= 0 && cross[b] > v) {
                cross[b + 1] = cross[b];
                b--;
            }
            cross[b + 1] = v;
        }
        for (int a = 0; a + 1 < count; a += 2) {
            rhspan(c, y, cross[a], cross[a + 1], col);
        }
    }
}

static inline void rproj(const rctx_t *c, int16_t e, int16_t n, int *sx, int *sy)
{
    float dx = (float)e - c->ve;
    float dy = (float)n - c->vn;
    float rx = dx * c->cosb - dy * c->sinb;
    float fy = dx * c->sinb + dy * c->cosb;
    float x = (float)c->cx + rx * c->scale;
    float y = (float)c->cy - fy * c->scale;
    if (x < -28000.0f) x = -28000.0f;
    else if (x > 28000.0f) x = 28000.0f;
    if (y < -28000.0f) y = -28000.0f;
    else if (y > 28000.0f) y = 28000.0f;
    *sx = (int)lroundf(x);
    *sy = (int)lroundf(y);
}

/* Project a road's points; returns false when the bbox misses the screen. */
static bool proj_road(const rctx_t *c, const vec_geom_t *g, const vec_road_t *r,
                      int *xs, int *ys, int *out_n)
{
    int n = r->n;
    if (n < 2 || n > 255) return false;
    int minx = 32767, maxx = -32768, miny = 32767, maxy = -32768;
    for (int i = 0; i < n; i++) {
        const vec_pt_t *p = &g->pts[r->begin + i];
        int x, y;
        rproj(c, p->e, p->n, &x, &y);
        xs[i] = x;
        ys[i] = y;
        if (x < minx) minx = x;
        if (x > maxx) maxx = x;
        if (y < miny) miny = y;
        if (y > maxy) maxy = y;
    }
    *out_n = n;
    return !(maxx < -16 || minx > c->w + 16 || maxy < -16 || miny > c->h + 16);
}

/* Shared by the draw passes (all called from nav_map_render under draw_mu);
 * kept off the stack because rendering runs in the LVGL task. */
static int s_pxs[256];
static int s_pys[256];

static bool is_area_cls(uint8_t cls)
{
    return cls == CLS_BUILDING || cls == CLS_PARK || cls == CLS_WATER || cls == CLS_BLOCK ||
           cls == CLS_WOOD || cls == CLS_GRASS;
}

static void draw_areas(const rctx_t *c, const vec_geom_t *g)
{
    static const uint8_t order[] = { CLS_BLOCK, CLS_GRASS, CLS_WOOD, CLS_PARK, CLS_WATER,
                                     CLS_BUILDING };
    int *xs = s_pxs;
    int *ys = s_pys;
    for (size_t oi = 0; oi < sizeof(order); oi++) {
        uint8_t cls = order[oi];
        for (int i = 0; i < g->nroad; i++) {
            const vec_road_t *r = &g->roads[i];
            if (r->cls != cls || r->n < 3) continue;
            int n = 0;
            if (!proj_road(c, g, r, xs, ys, &n)) continue;
            uint16_t col;
            switch (cls) {
            case CLS_BLOCK: col = c->pal->block; break;
            case CLS_GRASS: col = c->pal->park; break;
            case CLS_WOOD: col = c->pal->tree; break;
            case CLS_PARK: col = c->pal->park; break;
            case CLS_WATER: col = c->pal->water; break;
            default: col = c->pal->building; break;
            }
            fill_poly(c, xs, ys, n, col);
            if (cls == CLS_BUILDING && n <= 24) {
                for (int k = 1; k < n; k++) {
                    rline(c, xs[k - 1], ys[k - 1], xs[k], ys[k], 1, c->pal->building_edge);
                }
            }
        }
    }
}

/* layer: 0 = road casing, 1 = road fill, 2 = route casing, 3 = route fill.
 * Route layers go last so the planned route is never hidden under roads. */
static void draw_road_layer(const rctx_t *c, const vec_geom_t *g, int layer)
{
    int *xs = s_pxs;
    int *ys = s_pys;
    for (int i = 0; i < g->nroad; i++) {
        const vec_road_t *r = &g->roads[i];
        if (is_area_cls(r->cls)) continue;
        bool is_route = (r->cls == CLS_ROUTE || r->cls == CLS_CLIMB || r->cls == CLS_DESCEND);
        int w = 0;
        uint16_t col = 0;
        if (is_route) {
            if (layer == 2) {
                w = 14;
                col = c->pal->route_case;
            } else if (layer == 3) {
                w = 10;
                col = r->cls == CLS_CLIMB ? c->pal->climb
                      : r->cls == CLS_DESCEND ? c->pal->descend
                                              : c->pal->route;
            } else {
                continue;
            }
        } else {
            if (layer != 0 && layer != 1) continue;
            switch (r->cls) {
            case CLS_MINOR:
                if (layer == 0) { w = 5; col = c->pal->minor_case; }
                else { w = 3; col = c->pal->minor; }
                break;
            case CLS_STREET:
                if (layer == 0) { w = 7; col = c->pal->street_case; }
                else { w = 5; col = c->pal->street; }
                break;
            case CLS_MAJOR:
                if (layer == 0) { w = 10; col = c->pal->major_case; }
                else { w = 8; col = c->pal->major; }
                break;
            case CLS_HIGHWAY:
                if (layer == 0) { w = 13; col = c->pal->highway_case; }
                else { w = 11; col = c->pal->highway; }
                break;
            case CLS_PATH:
                if (layer != 1) continue;
                w = 2;
                col = c->pal->path;
                break;
            case CLS_CYCLE:
                if (layer != 1) continue;
                w = 3;
                col = c->pal->cycle;
                break;
            case CLS_RAIL:
                if (layer != 1) continue;
                w = 2;
                col = c->pal->rail;
                break;
            case CLS_STREAM:
                if (layer != 1) continue;
                w = 3;
                col = c->pal->stream;
                break;
            default:
                continue;
            }
        }
        int n = 0;
        if (!proj_road(c, g, r, xs, ys, &n)) continue;
        for (int k = 1; k < n; k++) {
            rline(c, xs[k - 1], ys[k - 1], xs[k], ys[k], w, col);
        }
    }
}

static void draw_pois(const rctx_t *c, const vec_geom_t *g)
{
    for (int i = 0; i < g->npoi; i++) {
        const vec_poi_t *p = &g->pois[i];
        int x, y;
        rproj(c, p->e, p->n, &x, &y);
        if (x < -12 || x > c->w + 12 || y < -12 || y > c->h + 12) continue;
        if (p->type == POI_LIGHT) {
            rdisk(c, x, y, 6, c->pal->dark ? RGB565(70, 74, 84) : RGB565(40, 44, 52));
            uint16_t dot = p->value == 2 ? RGB565(60, 220, 110)
                           : p->value == 1 ? RGB565(255, 200, 40)
                                           : RGB565(240, 60, 60);
            rdisk(c, x, y, 3, dot);
        } else if (p->type == POI_LIMIT) {
            rdisk(c, x, y, 8, RGB565(220, 40, 40));
            rdisk(c, x, y, 6, RGB565(255, 255, 255));
        } else {
            uint16_t col = kPoiColor[p->type];
            rdisk(c, x, y, 5, c->pal->dark ? RGB565(14, 16, 20) : RGB565(255, 255, 255));
            rdisk(c, x, y, 4, col);
        }
    }
}

static void draw_player(const rctx_t *c)
{
    int cx = c->cx;
    int cy = c->cy;
    rdisk(c, cx, cy, 18, RGB565(255, 255, 255));
    rdisk(c, cx, cy, 15, RGB565(46, 125, 247));
    /* Triangle pointing up (map is heading-up). */
    for (int row = -9; row <= 7; row++) {
        int half = (row + 9) * 6 / 16;
        rhspan(c, cy + row, cx - half, cx + half, RGB565(255, 255, 255));
    }
}

bool nav_map_render(uint16_t *fb, const nav_map_view_t *view)
{
    if (!s.ready || fb == NULL || view == NULL || view->width <= 0 || view->height <= 0) {
        return false;
    }
    if (xSemaphoreTake(s_draw_mu, pdMS_TO_TICKS(20)) != pdTRUE) {
        return false;
    }
    const vec_geom_t *g = s.live;
    if (g == NULL || !g->ok) {
        xSemaphoreGive(s_draw_mu);
        return false;
    }

    rctx_t c;
    memset(&c, 0, sizeof(c));
    c.fb = fb;
    c.w = view->width;
    c.h = view->height;
    c.cx = view->cx;
    c.cy = view->cy;
    c.pal = view->night ? &kNight : &kDay;

    double coslat = cos(g->lat * M_PI / 180.0);
    double kx = 111320.0 * coslat;
    double ky = 110540.0;
    c.ve = (float)((view->viewer_lng - g->lng) * kx);
    c.vn = (float)((view->viewer_lat - g->lat) * ky);
    float b = view->bearing_deg * (float)M_PI / 180.0f;
    c.sinb = sinf(b);
    c.cosb = cosf(b);
    float mpp = view->mpp > 0.05f ? view->mpp : 1.0f;
    c.scale = 1.0f / mpp;

    uint32_t total = (uint32_t)c.w * (uint32_t)c.h;
    for (uint32_t i = 0; i < total; i++) {
        fb[i] = c.pal->ground;
    }

    draw_areas(&c, g);
    draw_road_layer(&c, g, 0);
    draw_road_layer(&c, g, 1);
    draw_road_layer(&c, g, 2);
    draw_road_layer(&c, g, 3);
    draw_pois(&c, g);
    draw_player(&c);

    xSemaphoreGive(s_draw_mu);
    return true;
}
