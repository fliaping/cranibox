#include "internal.h"
#include <stdlib.h>

enum { SAMPLE_COUNT = 128, SEARCH_RANGE = 96, ANCHOR_COUNT = 4 };
typedef struct { uint8_t byte[8]; } word;
typedef struct { int x, y; word prior; } feature;

struct tailvision_analyzer {
    word prior[SAMPLE_COUNT];
    int dx, dy;
    uint32_t width, height;
    uint8_t size;
};

typedef struct {
    const uint8_t *plane;
    size_t pitch;
    int size, edge, height, noise, count;
    int dx, dy, best;
    feature points[SAMPLE_COUNT];
} search;

tailvision_analyzer *tailvision_analyzer_create(void) {
    return calloc(1, sizeof(tailvision_analyzer));
}

void tailvision_analyzer_destroy(tailvision_analyzer *a) { free(a); }

void tailvision_analyzer_reset(tailvision_analyzer *a) {
    if (a) memset(a, 0, sizeof(*a));
}

static word load(const search *s, int x, int y) {
    word v;
    size_t pos = (size_t)y * s->pitch + (size_t)x * (size_t)s->size;
    memcpy(v.byte, s->plane + pos, sizeof(v.byte));
    return v;
}

static int gradient(word v, int size) {
    int sum = 0;
    for (int i = size - 1; i + size < 8; i += size) {
        sum += abs((int)v.byte[i] - v.byte[i + size]);
    }
    return sum;
}

static int difference(word a, word b, int size) {
    if (memcmp(a.byte, b.byte, sizeof(a.byte)) == 0) return 0;
    int sum = 0;
    for (int i = size - 1; i < 8; i += size) sum += abs((int)a.byte[i] - b.byte[i]);
    return sum;
}

static void verify(search *s, int sx, int sy) {
    if ((!sx && !sy) || (sx == s->dx && sy == s->dy) ||
        abs(sx) > SEARCH_RANGE || abs(sy) > SEARCH_RANGE) return;
    int score = 0;
    for (int i = 0; i < s->count; ++i) {
        const feature *p = &s->points[i];
        int x = p->x + sx, y = p->y + sy;
        if (x >= 0 && y >= 0 && x <= s->edge && y < s->height &&
            difference(load(s, x, y), p->prior, s->size) <= s->noise) ++score;
        if (score + s->count - i - 1 <= s->best) return;
    }
    if (score > s->best) {
        s->best = score;
        s->dx = sx;
        s->dy = sy;
    }
}

static int shift(const search *s, const feature *p, bool vertical) {
    int origin = vertical ? p->y : p->x;
    int end = vertical ? s->height - 1 : s->edge;
    int lo = origin < SEARCH_RANGE ? -origin : -SEARCH_RANGE;
    int hi = end - origin < SEARCH_RANGE ? end - origin : SEARCH_RANGE;
    int best = 0, lowest = s->noise + 1;
    for (int i = lo; i <= hi; ++i) {
        word v = vertical ? load(s, p->x, p->y + i) : load(s, p->x + i, p->y);
        int cost = difference(v, p->prior, s->size);
        if (cost < lowest || (cost == lowest && abs(i) < abs(best))) {
            lowest = cost;
            best = i;
        }
    }
    return best;
}

static void displacement(search *s, int dx, int dy, const int *anchors, const int *strength) {
    if (!s->count) return;
    if (dx || dy) {
        verify(s, dx, dy);
        if (4 * s->best < 3 * s->count) {
            for (int y = dy ? -1 : 0; y <= (dy ? 1 : 0); ++y)
                for (int x = dx ? -1 : 0; x <= (dx ? 1 : 0); ++x)
                    verify(s, dx + x, dy + y);
        }
    }
    for (int i = 0; i < ANCHOR_COUNT && 4 * s->best < 3 * s->count; ++i) {
        if (!strength[i]) continue;
        const feature *p = &s->points[anchors[i]];
        int y = shift(s, p, true);
        if (y) verify(s, 0, y);
        if (4 * s->best >= 3 * s->count) break;
        int x = shift(s, p, false);
        if (x) verify(s, x, 0);
    }
}

tailvision_content tailvision_analyze(tailvision_analyzer *a, const uint8_t *luma,
                                      size_t bytes, size_t pitch, uint32_t width,
                                      uint32_t height, uint8_t size) {
    if (!a || !luma || (size != 1 && size != 2) || !height ||
        width < 8u / size || width > INT32_MAX - SEARCH_RANGE ||
        height > INT32_MAX - SEARCH_RANGE || width > SIZE_MAX / size) return (tailvision_content){0};
    size_t row = (size_t)width * size;
    if (pitch < row || bytes < row || height - 1u > (bytes - row) / pitch) return (tailvision_content){0};
    if (a->width != width || a->height != height || a->size != size) {
        tailvision_analyzer_reset(a);
        a->width = width;
        a->height = height;
        a->size = size;
    }
    search s;
    s.plane = luma;
    s.pitch = pitch;
    s.size = size;
    s.noise = 8 / size;
    s.edge = (int)width - s.noise;
    s.height = (int)height;
    s.count = s.dx = s.dy = s.best = 0;
    int low = 255, high = 0, detail = 0, changed = 0;
    int anchors[ANCHOR_COUNT] = {0}, strength[ANCHOR_COUNT] = {0};
    for (int i = 0; i < SAMPLE_COUNT; ++i) {
        int x = (int)((int64_t)i * s.edge / SAMPLE_COUNT);
        int rank = (i % 16) * (SAMPLE_COUNT / 16) + i / 16;
        int y = (int)((int64_t)rank * s.height / SAMPLE_COUNT);
        word v = load(&s, x, y);
        int code = v.byte[size - 1], weight = gradient(v, size);
        if (code < low) low = code;
        if (code > high) high = code;
        detail += weight;
        word old = a->prior[i];
        if (difference(v, old, size) <= s.noise) continue;
        changed += weight + 1;
        a->prior[i] = v;
        int info = gradient(old, size);
        if (info <= s.noise) continue;
        int bucket = i * ANCHOR_COUNT / SAMPLE_COUNT;
        if (info > strength[bucket]) {
            strength[bucket] = info;
            anchors[bucket] = s.count;
        }
        s.points[s.count++] = (feature){ x, y, old };
    }
    if (s.count > 1) displacement(&s, a->dx, a->dy, anchors, strength);
    a->dx = s.dx;
    a->dy = s.dy;
    double x = (double)abs(a->dx) / width, y = (double)abs(a->dy) / height;
    double distance = (double)s.best * (x + y - x * y);
    return (tailvision_content) {
        .changed = tv_min(1, (double)changed / (detail + SAMPLE_COUNT)),
        .moved = (double)s.best / tv_max(s.count, 1),
        .distance = distance / tv_max(s.best, 1),
        .luma_span = (double)(high - low) / 255,
        .available = true,
        .gradient = (double)detail / (SAMPLE_COUNT * (8 / size - 1) * 255)
    };
}
