// HarfBuzz + FreeType + Fontconfig text for ui on Linux (pkg/ui/linux/text_linux.c): TextRuns
// shaped into 32-byte GlyphInst against one R8 2048x2048 atlas in 4 subpixel bins, the same
// instances, clip rects and layout rules metal_mac.m makes with CoreText (single lines centred on
// their rect with an ellipsis when they overflow it, and runs taller than 2.2 lines wrapped at
// 1.0 times the face's line height with no paragraph spacing).
#define _POSIX_C_SOURCE 200809L
#include "ui_linux.h"
#include "../ui_ime.h"
#include "../ui_clips.h"
#if UI_LINUX_HAS_TEXT
UI_LINUX_DEP_LIB("harfbuzz");
UI_LINUX_DEP_LIB("fontconfig");
UI_LINUX_DEP_LIB("freetype");
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include FT_TRUETYPE_TABLES_H
#include <hb.h>
#include <hb-ft.h>

#define FONT_CACHE   96u
// The glyph map is open-addressed; GLYPH_BITS sizes it, a power of two.
#define GLYPH_BITS   14u
#define GLYPH_CAP    (1u << GLYPH_BITS)
#define SHAPE_INIT_CAP 4096u
#define SHAPE_CACHE_SETS       128u
#define SHAPE_CACHE_WAYS       4u
#define SHAPE_CACHE_CAP        (SHAPE_CACHE_SETS * SHAPE_CACHE_WAYS)
#define SHAPE_CACHE_MAX_BYTES  512u
#define SHAPE_CACHE_MAX_GLYPHS 256u
_Static_assert((SHAPE_CACHE_SETS & (SHAPE_CACHE_SETS - 1u)) == 0u, "SHAPE_CACHE_SETS must be power of two");
_Static_assert(SHAPE_CACHE_MAX_GLYPHS <= SHAPE_INIT_CAP, "SHAPE_CACHE_MAX_GLYPHS must fit SHAPE_INIT_CAP");
#define MAX_LINES    64u
#define PATH_CAP     1024u
// Largest glyph that fits an empty atlas with its 1 px border under `shelf + dim + 1 < UI_ATLAS_DIM`,
// so an oversized glyph is cached empty instead of triggering an atlas_full reset every frame.
#define GLYPH_MAX_PX        (UI_ATLAS_DIM - 3u)
// Above 128 px, keep one raster per glyph instead of four subpixel bins (matches metal_mac.m).
#define GLYPH_SINGLE_BIN_PX 128u
// Fallback faces and faces named by file take the slots after the last registrable one.
// The extra table grows on demand up to a bound; fallback choices are cached by character.
#define EXTRA_MAX            2048u
#define FALLBACK_CACHE_CAP   8192u
#define LIST_CAP             8u
_Static_assert((FALLBACK_CACHE_CAP & (FALLBACK_CACHE_CAP - 1u)) == 0u, "FALLBACK_CACHE_CAP must be power of two");
#define NO_EXTRA             UINT32_MAX

// Where a face slot's glyphs come from: a font file and the face inside it.
typedef struct {
    char path[PATH_CAP];
    int  index;
    bool set;
} FaceFile;

// One remembered fallback choice: cp is cp + 1 (0 is empty), extra is a face index or NO_EXTRA.
typedef struct {
    uint32_t cp;
    uint32_t extra;
    uint32_t weight;
    uint32_t lang;
    uint8_t  mono;
    uint8_t  color;
} FallbackEntry;

// One face at one pixel size. key is (slot << 16) | (pixel size in quarter pixels).
typedef struct {
    uint32_t   key;
    FT_Face    ft;
    hb_font_t *hb;
    float      ascent_px;
    float      descent_px;
    float      line_px;
    float      cap_px;
    // What a color font's bitmaps and advances are multiplied by to be one em wide, and 0 for an
    // outline font.
    float      strike_scale;
    uint64_t   last_use;
    bool       used;
} SizedFont;

typedef struct {
    uint64_t key;
    uint16_t x, y, w, h;
    int16_t  bx, by;
    bool     used;
} GlyphEntry;

// The fonts that Fontconfig sorts for one weight and language. A character takes the first that
// has it, so the choice does not depend on what was shaped before, and a width measured by one
// UiText is the width that another one draws.
typedef struct {
    FcFontSet *set;
    char       lang[4];
    int        weight;
} FontList;

// One character of the text being shaped.
typedef struct {
    uint32_t    cp;
    uint32_t    off;
    hb_script_t script;
    uint32_t    run_len; // entry i: the glyphs of right-to-left run i, of which there are no more than characters
} Char;

// One shaped glyph: its id in its face, its advance and offsets in pixels.
typedef struct {
    uint32_t gid;
    uint32_t cluster;
    float    adv, dx, dy;
    uint16_t slot; // of a fallback face, or 0 for the face of the run
} Shaped;

// One cached shaped run: keyed by (font_key, byte_len, bytes[0..byte_len]).
// `buf` holds a single allocation: `glyph_count` `Shaped` records followed by `byte_len` UTF-8 bytes.
typedef struct {
    uint64_t hash;
    uint64_t last_use;
    uint32_t font_key;
    uint32_t byte_len;
    uint32_t glyph_count;
    float    width_px;
    void    *buf;
    bool     used;
} ShapeEntry;

static inline const Shaped *shape_entry_glyphs(const ShapeEntry *e) {
    return (const Shaped *)e->buf;
}

static inline const uint8_t *shape_entry_bytes(const ShapeEntry *e) {
    return (const uint8_t *)e->buf + (size_t)e->glyph_count * sizeof(Shaped);
}

struct UiText {
    FT_Library   ft;
    float        scale;
    FaceFile     faces[UI_FACE_SLOTS];
    FaceFile    *extra;
    uint32_t     extra_count;
    uint32_t     extra_cap;
    FontList     lists[LIST_CAP];
    uint32_t     list_next;
    FallbackEntry fallback[FALLBACK_CACHE_CAP];
    Char        *chars;
    uint32_t     chars_cap;
    SizedFont    fonts[FONT_CACHE];
    uint64_t     clock;
    GlyphEntry   glyphs[GLYPH_CAP];
    uint8_t     *atlas;
    uint32_t     shelf_x, shelf_y, shelf_h;
    uint32_t     dirty_y0, dirty_y1;
    // Set when a glyph did not fit: ui_text_begin_frame starts the atlas over.
    bool         atlas_full;
    hb_buffer_t *buf;
    Shaped      *shaped;
    uint32_t     shaped_cap;
    ShapeEntry   shapes[SHAPE_CACHE_CAP];
};

static float srgb_to_lin(uint8_t c) {
    float s = (float)c / 255.0f;
    return s <= 0.04045f ? s / 12.92f : powf((s + 0.055f) / 1.055f, 2.4f);
}

// The Fontconfig weight of system weight w (0 regular, 1 medium, 2 semibold, 3 bold).
static int fc_weight(uint32_t w) {
    return w == 0 ? FC_WEIGHT_REGULAR : (w == 1 ? FC_WEIGHT_MEDIUM : (w == 2 ? FC_WEIGHT_SEMIBOLD : FC_WEIGHT_BOLD));
}

static bool name_matches(FcPattern *m, const char *object, const char *want) {
    FcChar8 *got = NULL;
    for (int i = 0; FcPatternGetString(m, object, i, &got) == FcResultMatch; i++) {
        if (got && strcasecmp((const char *)got, want) == 0) return true;
    }
    return false;
}

// The file Fontconfig answers for 'name' (a family, or a PostScript name when 'object' is
// FC_POSTSCRIPT_NAME) at 'weight'. With 'exact', only a face whose own name is 'name' counts:
// Fontconfig always answers something, so a substitute would otherwise pass for the family asked.
static bool fc_find(const char *object, const char *name, int weight, bool exact, FaceFile *out) {
    FcPattern *pat = FcPatternCreate();
    if (!pat) return false;
    FcPatternAddString(pat, object, (const FcChar8 *)name);
    FcPatternAddInteger(pat, FC_WEIGHT, weight);
    FcConfigSubstitute(NULL, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult res = FcResultNoMatch;
    FcPattern *m = FcFontMatch(NULL, pat, &res);
    bool ok = false;
    if (m) {
        FcChar8 *file = NULL;
        int index = 0;
        if (FcPatternGetString(m, FC_FILE, 0, &file) == FcResultMatch && file &&
            (!exact || name_matches(m, object, name))) {
            if (FcPatternGetInteger(m, FC_INDEX, 0, &index) != FcResultMatch) index = 0;
            snprintf(out->path, sizeof(out->path), "%s", (const char *)file);
            out->index = index;
            out->set = true;
            ok = true;
        }
        FcPatternDestroy(m);
    }
    FcPatternDestroy(pat);
    return ok;
}

static void forget_glyphs(UiText *t) {
    memset(t->glyphs, 0, sizeof(t->glyphs));
    memset(t->atlas, 0, (size_t)UI_ATLAS_DIM * UI_ATLAS_DIM);
    t->shelf_x = 1; t->shelf_y = 1; t->shelf_h = 0;
    t->dirty_y0 = 0; t->dirty_y1 = UI_ATLAS_DIM;
    t->atlas_full = false;
}

static void forget_shapes(UiText *t) {
    for (uint32_t i = 0; i < SHAPE_CACHE_CAP; i++) {
        free(t->shapes[i].buf);
    }
    memset(t->shapes, 0, sizeof(t->shapes));
}

static void drop_font(SizedFont *f) {
    if (f->hb) hb_font_destroy(f->hb);
    if (f->ft) FT_Done_Face(f->ft);
    memset(f, 0, sizeof(*f));
}

// Keeps a held face from being the LRU victim while another face is loaded.
static void touch_font(UiText *t, SizedFont *f) {
    if (f && f->used) f->last_use = ++t->clock;
}

UiText *ui_text_create(float scale) {
    UiText *t = calloc(1, sizeof(UiText));
    if (!t) return NULL;
    t->atlas = calloc((size_t)UI_ATLAS_DIM * UI_ATLAS_DIM, 1);
    t->buf = hb_buffer_create();
    if (!t->atlas || !hb_buffer_allocation_successful(t->buf) || FT_Init_FreeType(&t->ft) != 0 || !FcInit()) {
        ui_text_destroy(t);
        return NULL;
    }
    t->scale = (isfinite(scale) && scale >= 0.25f) ? scale : 1.0f;
    for (uint32_t w = 0; w < 4; w++) fc_find(FC_FAMILY, "sans-serif", fc_weight(w), false, &t->faces[w]);
    fc_find(FC_FAMILY, "monospace", FC_WEIGHT_REGULAR, false, &t->faces[UI_FACE_MONO]);
    fc_find(FC_FAMILY, "sans-serif", FC_WEIGHT_LIGHT, false, &t->faces[UI_FACE_LIGHT]);
    fc_find(FC_FAMILY, "monospace", FC_WEIGHT_REGULAR, false, &t->faces[UI_FACE_TABULAR_MONO]);
    if (!t->faces[0].set) {
        fprintf(stderr, "ui text: Fontconfig found no sans-serif face\n");
        ui_text_destroy(t);
        return NULL;
    }
    forget_glyphs(t);
    return t;
}

void ui_text_destroy(UiText *t) {
    if (!t) return;
    for (uint32_t i = 0; i < FONT_CACHE; i++) {
        if (t->fonts[i].used) drop_font(&t->fonts[i]);
    }
    if (t->buf) hb_buffer_destroy(t->buf);
    if (t->ft) FT_Done_FreeType(t->ft);
    free(t->shaped);
    free(t->chars);
    free(t->atlas);
    free(t->extra);
    forget_shapes(t);
    for (uint32_t i = 0; i < LIST_CAP; i++) {
        if (t->lists[i].set) FcFontSetDestroy(t->lists[i].set);
    }
    free(t);
}

void ui_text_set_scale(UiText *t, float scale) {
    if (!t || !isfinite(scale) || scale < 0.25f || scale == t->scale) return;
    // Faces are sized in pixels, and glyphs rasterized at the old scale would draw at the wrong size.
    t->scale = scale;
    for (uint32_t i = 0; i < FONT_CACHE; i++) {
        if (t->fonts[i].used) drop_font(&t->fonts[i]);
    }
    t->atlas_full = true;
    forget_shapes(t);
}

bool ui_text_begin_frame(UiText *t) {
    if (!t || !t->atlas_full) return false;
    forget_glyphs(t);
    return true;
}

// Splits a font file spec of the form "path#index" at its '#' and returns the index: the face in a
// collection, with a variable font's named instance in the high 16 bits. Without digits after a '#',
// or with a file of the whole name, 'spec' stays as it is and names the first face.
long ui_text_face_index(char *spec) {
    char *mark = strrchr(spec, '#');
    if (!mark || !mark[1] || mark[1 + strspn(mark + 1, "0123456789")] || access(spec, F_OK) == 0) return 0;
    errno = 0;
    long index = strtol(mark + 1, NULL, 10);
    if (errno != 0 || index > INT_MAX) return 0;
    *mark = 0;
    return index;
}

bool ui_text_register_face(UiText *t, uint32_t face, const uint8_t *spec, uint64_t spec_len, uint32_t weight) {
    if (!t || face < UI_FACE_USER || face >= UI_FACE_SLOTS || !spec || spec_len == 0 || spec_len >= PATH_CAP) return false;
    if (memchr(spec, 0, (size_t)spec_len) != NULL) return false;
    char name[PATH_CAP];
    memcpy(name, spec, (size_t)spec_len);
    name[spec_len] = 0;
    FaceFile found = { .set = false };
    if (memchr(name, '/', (size_t)spec_len)) {
        // A spec with a slash is a font file; it counts only when FreeType opens its face.
        long index = ui_text_face_index(name);
        FT_Face probe = NULL;
        if (FT_New_Face(t->ft, name, index, &probe) == 0) {
            FT_Done_Face(probe);
            snprintf(found.path, sizeof(found.path), "%s", name);
            found.index = (int)index;
            found.set = true;
        }
    } else {
        int w = fc_weight(weight > 3 ? 3 : weight);
        if (!fc_find(FC_FAMILY, name, w, true, &found)) fc_find(FC_POSTSCRIPT_NAME, name, w, true, &found);
    }
    // Whatever the slot held before, no glyph or sized face made from it is used again.
    for (uint32_t i = 0; i < FONT_CACHE; i++) {
        if (t->fonts[i].used && (t->fonts[i].key >> 16) == face) drop_font(&t->fonts[i]);
    }
    t->atlas_full = true;
    forget_shapes(t);
    t->faces[face] = found;
    return found.set;
}

// A font of color bitmaps (CBDT or sbix), which FreeType draws at its own fixed sizes only.
static bool color_bitmaps(FT_Face face) {
    return !FT_IS_SCALABLE(face) && FT_HAS_COLOR(face) && FT_HAS_FIXED_SIZES(face);
}

// Picks the smallest of a color font's sizes that is at least 'px' tall, or its largest, and returns
// what to multiply it by to make its glyphs 'px' wide: 0 when the font can't be read.
static float select_strike(FT_Face face, float px) {
    int best = 0;
    for (int i = 1; i < face->num_fixed_sizes; i++) {
        float have = (float)face->available_sizes[best].y_ppem / 64.0f;
        float size = (float)face->available_sizes[i].y_ppem / 64.0f;
        if (have < px ? size > have : size >= px && size < have) best = i;
    }
    if (FT_Select_Size(face, best) != 0 || face->size->metrics.max_advance <= 0) return 0.0f;
    return px / ((float)face->size->metrics.max_advance / 64.0f);
}

// Slot or extra face 'slot' at 'px_q4' quarter pixels, made on first use and kept in a small LRU;
// a slot nobody filled is the regular sans.
static SizedFont *sized_font(UiText *t, uint32_t slot, uint32_t px_q4) {
    const FaceFile *ff;
    if (slot >= UI_FACE_SLOTS && slot - UI_FACE_SLOTS < t->extra_count) {
        ff = &t->extra[slot - UI_FACE_SLOTS];
    } else {
        if (slot >= UI_FACE_SLOTS || !t->faces[slot].set) slot = 0;
        ff = &t->faces[slot];
    }
    uint32_t key = (slot << 16) | px_q4;
    uint32_t free_ix = FONT_CACHE, cold = FONT_CACHE;
    for (uint32_t i = 0; i < FONT_CACHE; i++) {
        SizedFont *f = &t->fonts[i];
        if (f->used && f->key == key) {
            f->last_use = ++t->clock;
            return f;
        }
        if (!f->used) {
            if (free_ix == FONT_CACHE) free_ix = i;
        } else if (cold == FONT_CACHE || f->last_use < t->fonts[cold].last_use) {
            cold = i;
        }
    }
    // Evicting a sized face leaves the atlas alone: a raster stays keyed by slot, size and glyph,
    // and the face made again for that key is the same face.
    SizedFont *f = &t->fonts[free_ix < FONT_CACHE ? free_ix : cold];
    FT_Face face = NULL;
    if (FT_New_Face(t->ft, ff->path, ff->index, &face) != 0) return NULL;
    float strike_scale = 0.0f;
    if (color_bitmaps(face)) {
        strike_scale = select_strike(face, (float)px_q4 / 4.0f);
    }
    if (strike_scale == 0.0f && FT_Set_Char_Size(face, 0, (FT_F26Dot6)(px_q4 * 16u), 72, 72) != 0) {
        FT_Done_Face(face);
        return NULL;
    }
    hb_font_t *hb = hb_ft_font_create_referenced(face);
    if (!hb) {
        FT_Done_Face(face);
        return NULL;
    }
    hb_ft_font_set_load_flags(hb, strike_scale > 0.0f ? FT_LOAD_COLOR : UI_TEXT_LOAD_FLAGS);
    if (f->used) drop_font(f);
    f->key = key;
    f->ft = face;
    f->hb = hb;
    f->strike_scale = strike_scale;
    float metric = strike_scale > 0.0f ? strike_scale / 64.0f : 1.0f / 64.0f;
    f->ascent_px = (float)face->size->metrics.ascender * metric;
    f->descent_px = -(float)face->size->metrics.descender * metric;
    f->line_px = fmaxf((float)face->size->metrics.height * metric, f->ascent_px + f->descent_px);
    float cap_px = 0.0f;
    const TT_OS2 *os2 = (const TT_OS2 *)FT_Get_Sfnt_Table(face, FT_SFNT_OS2);
    if (os2 && os2->version >= 2u && os2->version != 0xFFFFu && os2->sCapHeight > 0 && face->units_per_EM > 0u) {
        cap_px = (float)FT_MulFix(os2->sCapHeight, face->size->metrics.y_scale) / 64.0f;
    }
    if (!(cap_px > 0.0f)) {
        FT_UInt h_gid = FT_Get_Char_Index(face, 'H');
        if (h_gid != 0u && FT_Load_Glyph(face, h_gid, UI_TEXT_LOAD_FLAGS) == 0) {
            if (face->glyph->metrics.horiBearingY > 0) {
                cap_px = (float)face->glyph->metrics.horiBearingY / 64.0f;
            } else if (face->glyph->metrics.height > 0) {
                cap_px = (float)face->glyph->metrics.height / 64.0f;
            }
        }
    }
    f->cap_px = cap_px > 0.0f ? cap_px : 0.0f;
    f->last_use = ++t->clock;
    f->used = true;
    return f;
}

static SizedFont *get_font(UiText *t, uint32_t slot, uint16_t size_milli) {
    // A zero size is the invalid/non-positive sentinel: draw nothing, never clamp up to 6 pt.
    if (!t || size_milli == 0u) return NULL;
    float pt = (float)size_milli / 16.0f;
    if (pt < 6.0f) pt = 6.0f;
    float q4 = roundf(pt * t->scale * 4.0f);
    return sized_font(t, slot, q4 < 24.0f ? 24u : (q4 > 65535.0f ? 65535u : (uint32_t)q4));
}

// Takes a 'w' by 'h' block of the atlas, starting at a column that is a multiple of 'align', and
// marks it for upload. False when the atlas has no room left.
static bool atlas_place(UiText *t, uint32_t w, uint32_t h, uint32_t align, uint32_t *x, uint32_t *y) {
    uint32_t ax = (t->shelf_x + align - 1u) / align * align, ay = t->shelf_y, sh = t->shelf_h;
    if (ax + w + 1u >= UI_ATLAS_DIM) {
        ax = align;
        ay += sh + 1u;
        sh = 0u;
    }
    if (ay + h + 1u >= UI_ATLAS_DIM) {
        // Never wipe here: glyphs this frame already placed name these texels.
        t->atlas_full = true;
        return false;
    }
    t->shelf_x = ax + w + 1u;
    t->shelf_y = ay;
    t->shelf_h = h > sh ? h : sh;
    if (ay < t->dirty_y0) t->dirty_y0 = ay;
    if (ay + h > t->dirty_y1) t->dirty_y1 = ay + h;
    *x = ax;
    *y = ay;
    return true;
}

static size_t row_bytes(const FT_Bitmap *bm) {
    return bm->pitch >= 0 ? (size_t)bm->pitch : (size_t)(-(ptrdiff_t)bm->pitch);
}

// Row 'y' from the top. A negative pitch is FreeType's bottom-up flow: the buffer holds the last row
// first, so row y sits (rows - 1 - y) rows of |pitch| bytes past the buffer, never before it.
static const uint8_t *bitmap_row(const FT_Bitmap *bm, uint32_t y) {
    return bm->buffer + (size_t)(bm->pitch >= 0 ? y : bm->rows - 1u - y) * row_bytes(bm);
}

// Writes the average of the part of 'bm' under one pixel of its copy scaled by 'scale' as red, green,
// blue and alpha. FreeType's color bitmaps are BGRA with the alpha multiplied in.
static void scaled_pixel(const FT_Bitmap *bm, float scale, uint32_t col, uint32_t row, uint8_t *rgba) {
    float x0 = (float)col / scale, x1 = fminf((float)(col + 1u) / scale, (float)bm->width);
    float y0 = (float)row / scale, y1 = fminf((float)(row + 1u) / scale, (float)bm->rows);
    float sum[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    for (uint32_t y = (uint32_t)y0; (float)y < y1; y++) {
        float tall = fminf((float)(y + 1u), y1) - fmaxf((float)y, y0);
        for (uint32_t x = (uint32_t)x0; (float)x < x1; x++) {
            float part = tall * (fminf((float)(x + 1u), x1) - fmaxf((float)x, x0));
            const uint8_t *bgra = bitmap_row(bm, y) + (size_t)x * 4u;
            for (int c = 0; c < 4; c++) sum[c] += part * (float)bgra[c];
        }
    }
    float area = 1.0f / (scale * scale);
    rgba[0] = (uint8_t)fminf(sum[2] / area + 0.5f, 255.0f);
    rgba[1] = (uint8_t)fminf(sum[1] / area + 0.5f, 255.0f);
    rgba[2] = (uint8_t)fminf(sum[0] / area + 0.5f, 255.0f);
    rgba[3] = (uint8_t)fminf(sum[3] / area + 0.5f, 255.0f);
}

// A color glyph scaled to its size. The atlas has one channel, so each of its pixels takes four
// texels side by side: red, green, blue and alpha.
static void raster_color(UiText *t, SizedFont *f, uint32_t gid, GlyphEntry *e) {
    if (FT_Load_Glyph(f->ft, gid, FT_LOAD_COLOR) != 0) return;
    const FT_Bitmap *bm = &f->ft->glyph->bitmap;
    if (!bm->buffer || bm->pixel_mode != FT_PIXEL_MODE_BGRA || row_bytes(bm) < (size_t)bm->width * 4u) return;

    float scale = f->strike_scale;
    uint32_t w = (uint32_t)roundf((float)bm->width * scale);
    uint32_t h = (uint32_t)roundf((float)bm->rows * scale);
    uint32_t ax = 0u, ay = 0u;
    if (w == 0u || h == 0u || w > GLYPH_MAX_PX / 4u || h > GLYPH_MAX_PX) return;
    if (!atlas_place(t, w * 4u, h, 4u, &ax, &ay)) {
        e->used = false;
        return;
    }
    for (uint32_t r = 0; r < h; r++) {
        uint8_t *line = t->atlas + (size_t)(ay + r) * UI_ATLAS_DIM + ax;
        for (uint32_t c = 0; c < w; c++) scaled_pixel(bm, scale, c, r, line + (size_t)c * 4u);
    }
    e->x = (uint16_t)ax;
    e->y = (uint16_t)ay;
    e->w = (uint16_t)w;
    e->h = (uint16_t)h;
    e->bx = (int16_t)roundf((float)f->ft->glyph->bitmap_left * scale);
    e->by = (int16_t)roundf((float)f->ft->glyph->bitmap_top * scale);
}

static const GlyphEntry *raster(UiText *t, SizedFont *f, uint32_t gid, uint32_t subbin) {
    // slot and size 25 bits | glyph 24 | subpixel bin 2.
    uint64_t key = ((uint64_t)f->key << 26) | ((uint64_t)(gid & 0xFFFFFFu) << 2) | (uint64_t)(subbin & 3u);
    uint32_t home = (uint32_t)((key * 0x9E3779B97F4A7C15uLL) >> (64u - GLYPH_BITS));
    uint32_t ix = GLYPH_CAP;
    for (uint32_t probe = 0; probe < 64u; probe++) {
        uint32_t i = (home + probe) & (GLYPH_CAP - 1u);
        if (!t->glyphs[i].used) { ix = i; break; }
        if (t->glyphs[i].key == key) return &t->glyphs[i];
    }
    // 64 occupied probes is a saturated map, not a missing glyph: start over.
    if (ix == GLYPH_CAP) { t->atlas_full = true; return NULL; }
    GlyphEntry *e = &t->glyphs[ix];

    if (f->strike_scale > 0.0f) {
        *e = (GlyphEntry){ .key = key, .used = true };
        raster_color(t, f, gid, e);
        // An entry left unused is one the atlas had no room for.
        return e->used ? e : NULL;
    }

    FT_Vector delta = { (FT_Pos)(subbin * 16u), 0 };
    FT_Set_Transform(f->ft, NULL, &delta);
    FT_Error err = FT_Load_Glyph(f->ft, gid, UI_TEXT_LOAD_FLAGS);
    if (!err) err = FT_Render_Glyph(f->ft->glyph, FT_RENDER_MODE_NORMAL);
    FT_Set_Transform(f->ft, NULL, NULL);
    const FT_Bitmap *bm = &f->ft->glyph->bitmap;
    uint32_t gw = err ? 0u : bm->width;
    uint32_t gh = err ? 0u : bm->rows;
    FT_Int bl = err ? 0 : f->ft->glyph->bitmap_left;
    FT_Int bt = err ? 0 : f->ft->glyph->bitmap_top;
    if (gw == 0 || gh == 0 || gw > GLYPH_MAX_PX || gh > GLYPH_MAX_PX ||
        bl < INT16_MIN || bl > INT16_MAX || bt < INT16_MIN || bt > INT16_MAX ||
        !bm->buffer || row_bytes(bm) < gw || bm->pixel_mode != FT_PIXEL_MODE_GRAY) {
        // Nothing to draw (a space, a colour bitmap, or larger than the atlas): remember that, so it is not loaded again.
        *e = (GlyphEntry){ .key = key, .used = true };
        return e;
    }
    uint32_t ax = 0u, ay = 0u;
    if (!atlas_place(t, gw, gh, 1u, &ax, &ay)) return NULL;
    for (uint32_t r = 0; r < gh; r++) {
        memcpy(t->atlas + (size_t)(ay + r) * UI_ATLAS_DIM + ax, bitmap_row(bm, r), gw);
    }
    *e = (GlyphEntry){
        .key = key,
        .x = (uint16_t)ax, .y = (uint16_t)ay, .w = (uint16_t)gw, .h = (uint16_t)gh,
        .bx = (int16_t)bl, .by = (int16_t)bt,
        .used = true,
    };
    return e;
}

static uint64_t hash_shape_key(uint32_t font_key, const uint8_t *s, uint32_t len) {
    uint64_t h = 0xcbf29ce484222325uLL;
    for (uint32_t b = 0; b < 4u; b++) {
        h = (h ^ (((uint64_t)font_key >> (b * 8u)) & 0xFFuLL)) * 0x00000100000001b3uLL;
    }
    for (uint32_t b = 0; b < 4u; b++) {
        h = (h ^ (((uint64_t)len >> (b * 8u)) & 0xFFuLL)) * 0x00000100000001b3uLL;
    }
    for (uint32_t i = 0; i < len; i++) {
        h = (h ^ (uint64_t)s[i]) * 0x00000100000001b3uLL;
    }
    h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9uLL;
    h = (h ^ (h >> 27)) * 0x94d049bb133111ebuLL;
    return h ^ (h >> 31);
}

// Grows the reusable shaped-glyph scratch buffer to hold at least 'need' glyphs.
// On allocation failure or overflow, keeps the existing buffer and returns its capacity.
static uint32_t ensure_shaped(UiText *t, uint32_t need) {
    if (need <= t->shaped_cap) return need;
    if ((size_t)need > SIZE_MAX / sizeof(Shaped)) return t->shaped_cap;
    uint32_t next = t->shaped_cap ? t->shaped_cap : SHAPE_INIT_CAP;
    while (next < need) {
        if (next > UINT32_MAX / 2u) { next = need; break; }
        next *= 2u;
    }
    if ((size_t)next > SIZE_MAX / sizeof(Shaped)) next = need;
    Shaped *grown = realloc(t->shaped, (size_t)next * sizeof(Shaped));
    if (!grown) return t->shaped_cap;
    t->shaped = grown;
    t->shaped_cap = next;
    return need;
}

// Grows the table of characters to hold 'need', and answers how many it holds.
static uint32_t ensure_chars(UiText *t, uint32_t need) {
    if (need <= t->chars_cap) return t->chars_cap;
    uint32_t next = t->chars_cap ? t->chars_cap : SHAPE_INIT_CAP;
    while (next < need && next <= UINT32_MAX / 2u) next *= 2u;
    if (next < need || (size_t)next > SIZE_MAX / sizeof(Char)) return t->chars_cap;
    Char *grown = realloc(t->chars, (size_t)next * sizeof(Char));
    if (!grown) return t->chars_cap;
    t->chars = grown;
    t->chars_cap = next;
    return next;
}

// The Fontconfig weight of a face, so that a fallback is as heavy.
static int weight_of(FT_Face face) {
    const TT_OS2 *os2 = (const TT_OS2 *)FT_Get_Sfnt_Table(face, FT_SFNT_OS2);
    if (os2 && os2->version != 0xFFFFu && os2->usWeightClass > 0u) return FcWeightFromOpenType(os2->usWeightClass);
    return (face->style_flags & FT_STYLE_FLAG_BOLD) != 0 ? FC_WEIGHT_BOLD : FC_WEIGHT_REGULAR;
}

// All fonts, in the order Fontconfig prefers them for a sans of this weight and language.
static const FcFontSet *sorted_fonts(UiText *t, const char *lang, int weight) {
    for (uint32_t i = 0; i < LIST_CAP; i++) {
        const FontList *l = &t->lists[i];
        if (l->set && l->weight == weight && strcmp(l->lang, lang) == 0) return l->set;
    }
    FcPattern *pat = FcPatternCreate();
    if (!pat) return NULL;
    FcPatternAddString(pat, FC_FAMILY, (const FcChar8 *)"sans-serif");
    FcPatternAddInteger(pat, FC_WEIGHT, weight);
    if (lang[0]) FcPatternAddString(pat, FC_LANG, (const FcChar8 *)lang);
    FcConfigSubstitute(NULL, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult res = FcResultNoMatch;
    FontList *l = &t->lists[t->list_next++ % LIST_CAP];
    if (l->set) FcFontSetDestroy(l->set);
    *l = (FontList){ .set = FcFontSort(NULL, pat, FcFalse, NULL, &res), .weight = weight };
    snprintf(l->lang, sizeof(l->lang), "%s", lang);
    FcPatternDestroy(pat);
    return l->set;
}

// The first outline font of the list that has 'cp'. A fixed-width face takes a fixed-width font
// when the list has one, and otherwise the first font as for any other face.
static bool fc_find_char(UiText *t, uint32_t cp, const char *lang, int weight, bool fixed_width, FaceFile *out) {
    const FcFontSet *found = sorted_fonts(t, lang, weight);
    for (int pass = fixed_width ? 0 : 1; pass < 2; pass++) {
        bool want_mono = pass == 0;
        for (int i = 0; found && i < found->nfont; i++) {
            FcCharSet *has = NULL;
            FcBool color = FcFalse, scalable = FcFalse;
            FcChar8 *file = NULL;
            int index = 0, spacing = 0;
            if (FcPatternGetCharSet(found->fonts[i], FC_CHARSET, 0, &has) != FcResultMatch || !FcCharSetHasChar(has, cp)) continue;
            if (want_mono && (FcPatternGetInteger(found->fonts[i], FC_SPACING, 0, &spacing) != FcResultMatch || spacing != FC_MONO)) continue;
            FcPatternGetBool(found->fonts[i], FC_COLOR, 0, &color);
            FcPatternGetBool(found->fonts[i], FC_SCALABLE, 0, &scalable);
            if (color || !scalable) continue;
            if (FcPatternGetString(found->fonts[i], FC_FILE, 0, &file) != FcResultMatch || !file) continue;
            if (FcPatternGetInteger(found->fonts[i], FC_INDEX, 0, &index) != FcResultMatch) index = 0;
            snprintf(out->path, sizeof(out->path), "%s", (const char *)file);
            out->index = index;
            out->set = true;
            return true;
        }
    }
    return false;
}

// The first color bitmap font of the list that has 'cp'. Fontconfig calls some of them scalable,
// and also lists color fonts made of outlines, so FreeType says which each one is.
static bool fc_find_color_char(UiText *t, uint32_t cp, const char *lang, int weight, FaceFile *out) {
    const FcFontSet *found = sorted_fonts(t, lang, weight);
    for (int i = 0; found && i < found->nfont; i++) {
        FcCharSet *has = NULL;
        FcBool color = FcFalse;
        FcChar8 *file = NULL;
        int index = 0;
        if (FcPatternGetCharSet(found->fonts[i], FC_CHARSET, 0, &has) != FcResultMatch || !FcCharSetHasChar(has, cp)) continue;
        if (FcPatternGetBool(found->fonts[i], FC_COLOR, 0, &color) != FcResultMatch || !color) continue;
        if (FcPatternGetString(found->fonts[i], FC_FILE, 0, &file) != FcResultMatch || !file) continue;
        if (FcPatternGetInteger(found->fonts[i], FC_INDEX, 0, &index) != FcResultMatch) index = 0;
        FT_Face face = NULL;
        if (FT_New_Face(t->ft, (const char *)file, index, &face) != 0) continue;
        bool usable = color_bitmaps(face);
        FT_Done_Face(face);
        if (!usable) continue;
        snprintf(out->path, sizeof(out->path), "%s", (const char *)file);
        out->index = index;
        out->set = true;
        return true;
    }
    return false;
}

// The extra slot of a font file, added on first use, or NO_EXTRA when the table is full.
static uint32_t extra_slot(UiText *t, const char *path, int index) {
    uint32_t i = 0;
    while (i < t->extra_count && (t->extra[i].index != index || strcmp(t->extra[i].path, path) != 0)) i++;
    if (i < t->extra_count) return i;
    if (t->extra_count == EXTRA_MAX) return NO_EXTRA;
    if (t->extra_count == t->extra_cap) {
        uint32_t cap = t->extra_cap ? t->extra_cap * 2u : 16u;
        if (cap > EXTRA_MAX) cap = EXTRA_MAX;
        FaceFile *grown = realloc(t->extra, (size_t)cap * sizeof *grown);
        if (!grown) return NO_EXTRA;
        t->extra = grown;
        t->extra_cap = cap;
    }
    t->extra[i] = (FaceFile){ .index = index, .set = true };
    snprintf(t->extra[i].path, sizeof(t->extra[i].path), "%s", path);
    t->extra_count++;
    return i;
}

static uint32_t lang_key(const char *lang) {
    uint32_t key = 0;
    for (unsigned i = 0; i < 4u && lang[i]; i++) key |= (uint32_t)(uint8_t)lang[i] << (i * 8u);
    return key;
}

static uint32_t fallback_home(uint32_t cp, int weight, uint32_t lang, bool mono) {
    uint64_t h = ((uint64_t)cp << 32) ^ (uint32_t)weight;
    h ^= ((uint64_t)lang << 8) | (uint64_t)(mono ? 1u : 0u);
    h = (h ^ (h >> 33)) * 0xff51afd7ed558ccduLL;
    h = (h ^ (h >> 33)) * 0xc4ceb9fe1a85ec53uLL;
    return (uint32_t)(h ^ (h >> 33));
}

// A face of the size of 'base' that has 'cp', a color one or an outline one, or NULL. The answer is
// remembered by character, language, weight, fixed-widthness and color.
static SizedFont *fallback_font(UiText *t, SizedFont *base, uint32_t cp, const char *lang, bool color) {
    int weight = weight_of(base->ft);
    bool fixed_width = !color && FT_IS_FIXED_WIDTH(base->ft) != 0;
    uint32_t key = cp + 1u;
    uint32_t lkey = lang_key(lang);
    uint8_t mono = fixed_width ? 1u : 0u;
    uint32_t home = fallback_home(key, weight, lkey, mono) & (FALLBACK_CACHE_CAP - 1u);
    uint32_t slot = home;
    for (uint32_t probe = 0; probe < FALLBACK_CACHE_CAP; probe++) {
        uint32_t i = (home + probe) & (FALLBACK_CACHE_CAP - 1u);
        FallbackEntry *e = &t->fallback[i];
        if (e->cp == 0u) { slot = i; break; }
        if (e->cp == key && e->weight == (uint32_t)weight && e->lang == lkey && e->mono == mono && e->color == color) {
            if (e->extra == NO_EXTRA) return NULL;
            touch_font(t, base);
            return sized_font(t, UI_FACE_SLOTS + e->extra, base->key & 0xFFFFu);
        }
        if (probe + 1u == FALLBACK_CACHE_CAP) slot = home;
    }
    FaceFile file = { .set = false };
    uint32_t extra = NO_EXTRA;
    if (color ? fc_find_color_char(t, cp, lang, weight, &file)
              : fc_find_char(t, cp, lang, weight, fixed_width, &file)) {
        extra = extra_slot(t, file.path, file.index);
        if (extra == NO_EXTRA) return NULL;
    }
    t->fallback[slot] = (FallbackEntry){
        .cp = key, .extra = extra, .weight = (uint32_t)weight, .lang = lkey, .mono = mono, .color = color,
    };
    if (extra == NO_EXTRA) return NULL;
    touch_font(t, base);
    return sized_font(t, UI_FACE_SLOTS + extra, base->key & 0xFFFFu);
}

// A character that a font need not have: joiners, variation selectors and tags.
static bool ignorable(uint32_t cp) {
    return cp == 0x200Cu || cp == 0x200Du || (cp >= 0xFE00u && cp <= 0xFE0Fu) || (cp >= 0xE0000u && cp <= 0xE01EFu);
}

// A character that stays with the one before it.
static bool extends(uint32_t cp) {
    if (ignorable(cp)) return true;
    hb_unicode_general_category_t g = hb_unicode_general_category(hb_unicode_funcs_get_default(), cp);
    return g == HB_UNICODE_GENERAL_CATEGORY_NON_SPACING_MARK || g == HB_UNICODE_GENERAL_CATEGORY_SPACING_MARK ||
        g == HB_UNICODE_GENERAL_CATEGORY_ENCLOSING_MARK;
}

static bool is_skin_tone(uint32_t cp) {
    return cp >= 0x1F3FBu && cp <= 0x1F3FFu;
}

// Where the characters that a skin tone colours are: hands and people.
static bool takes_skin_tone(uint32_t cp) {
    return cp == 0x261Du || cp == 0x26F9u || (cp >= 0x270Au && cp <= 0x270Du) || (cp >= 0x1F385u && cp <= 0x1FAF8u);
}

static bool covers(const SizedFont *f, const Char *c, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) {
        // No font has a glyph for a control character, so none is sought.
        if (c[i].cp >= 0x20u && !ignorable(c[i].cp) && FT_Get_Char_Index(f->ft, c[i].cp) == 0u) return false;
    }
    return true;
}

// The characters Unicode 16 draws as emoji without being asked to, as first and last pairs.
static const uint32_t EMOJI_RANGES[] = {
    0x231A, 0x231B, 0x23E9, 0x23EC, 0x23F0, 0x23F0, 0x23F3, 0x23F3, 0x25FD, 0x25FE, 0x2614, 0x2615,
    0x2648, 0x2653, 0x267F, 0x267F, 0x2693, 0x2693, 0x26A1, 0x26A1, 0x26AA, 0x26AB, 0x26BD, 0x26BE,
    0x26C4, 0x26C5, 0x26CE, 0x26CE, 0x26D4, 0x26D4, 0x26EA, 0x26EA, 0x26F2, 0x26F3, 0x26F5, 0x26F5,
    0x26FA, 0x26FA, 0x26FD, 0x26FD, 0x2705, 0x2705, 0x270A, 0x270B, 0x2728, 0x2728, 0x274C, 0x274C,
    0x274E, 0x274E, 0x2753, 0x2755, 0x2757, 0x2757, 0x2795, 0x2797, 0x27B0, 0x27B0, 0x27BF, 0x27BF,
    0x2B1B, 0x2B1C, 0x2B50, 0x2B50, 0x2B55, 0x2B55, 0x1F004, 0x1F004, 0x1F0CF, 0x1F0CF,
    0x1F18E, 0x1F18E, 0x1F191, 0x1F19A, 0x1F1E6, 0x1F1FF, 0x1F201, 0x1F201, 0x1F21A, 0x1F21A,
    0x1F22F, 0x1F22F, 0x1F232, 0x1F236, 0x1F238, 0x1F23A, 0x1F250, 0x1F251, 0x1F300, 0x1F320,
    0x1F32D, 0x1F335, 0x1F337, 0x1F37C, 0x1F37E, 0x1F393, 0x1F3A0, 0x1F3CA, 0x1F3CF, 0x1F3D3,
    0x1F3E0, 0x1F3F0, 0x1F3F4, 0x1F3F4, 0x1F3F8, 0x1F43E, 0x1F440, 0x1F440, 0x1F442, 0x1F4FC,
    0x1F4FF, 0x1F53D, 0x1F54B, 0x1F54E, 0x1F550, 0x1F567, 0x1F57A, 0x1F57A, 0x1F595, 0x1F596,
    0x1F5A4, 0x1F5A4, 0x1F5FB, 0x1F64F, 0x1F680, 0x1F6C5, 0x1F6CC, 0x1F6CC, 0x1F6D0, 0x1F6D2,
    0x1F6D5, 0x1F6D7, 0x1F6DC, 0x1F6DF, 0x1F6EB, 0x1F6EC, 0x1F6F4, 0x1F6FC, 0x1F7E0, 0x1F7EB,
    0x1F7F0, 0x1F7F0, 0x1F90C, 0x1F93A, 0x1F93C, 0x1F945, 0x1F947, 0x1F9FF, 0x1FA70, 0x1FA7C,
    0x1FA80, 0x1FA89, 0x1FA8F, 0x1FAC6, 0x1FACE, 0x1FADC, 0x1FADF, 0x1FAE9, 0x1FAF0, 0x1FAF8,
};

// Whether a character with its marks asks to be drawn as an emoji: by the emoji selector, a skin tone,
// a joiner or a keycap, or by being one of those characters. The text selector says it does not.
static bool wants_emoji(const Char *c, uint32_t n) {
    bool selector = false, skin = false, joiner = false, keycap = false;
    for (uint32_t i = 1u; i < n; i++) {
        if (c[i].cp == 0xFE0Eu) return false;
        selector |= c[i].cp == 0xFE0Fu;
        skin |= is_skin_tone(c[i].cp);
        joiner |= c[i].cp == 0x200Du;
        keycap |= c[i].cp == 0x20E3u;
    }
    uint32_t cp = c[0].cp;
    if (cp < 0x80u) return selector && keycap;
    if (selector || skin || joiner) return true;
    for (size_t i = 0; i < sizeof(EMOJI_RANGES) / sizeof(EMOJI_RANGES[0]); i += 2u) {
        if (cp <= EMOJI_RANGES[i + 1u]) return cp >= EMOJI_RANGES[i];
    }
    return false;
}

// The characters of the text with their scripts. A space, digit or mark has the script of its
// neighbours. Kana or Hangul set the language, which picks the glyph shapes of shared Han characters.
// '*end_at' is where reading stopped: before 'len' only when there is no memory for more.
static uint32_t read_chars(UiText *t, const uint8_t *s, uint32_t len, const char **lang, uint32_t *end_at) {
    hb_unicode_funcs_t *uni = hb_unicode_funcs_get_default();
    uint32_t n = 0, at = 0;
    hb_script_t last = HB_SCRIPT_COMMON, first = HB_SCRIPT_COMMON;
    *lang = "";
    for (; at < len && ensure_chars(t, n + 1u) > n; n++) {
        uint32_t cp = ui_utf8_scalar_at(s, len, at);
        hb_script_t script = hb_unicode_script(uni, cp);
        if (script == HB_SCRIPT_COMMON || script == HB_SCRIPT_INHERITED || script == HB_SCRIPT_UNKNOWN) script = last;
        else last = script;
        if (first == HB_SCRIPT_COMMON) first = script;
        if (script == HB_SCRIPT_HIRAGANA || script == HB_SCRIPT_KATAKANA) *lang = "ja";
        else if (script == HB_SCRIPT_HANGUL) *lang = "ko";
        t->chars[n] = (Char){ .cp = cp, .off = at, .script = script };
        for (at++; at < len && (s[at] & 0xC0u) == 0x80u; at++) {}
    }
    for (uint32_t i = 0; i < n && t->chars[i].script == HB_SCRIPT_COMMON; i++) t->chars[i].script = first;
    *end_at = at;
    return n;
}

// Shapes the characters [from, to), of one face and script, onto the end of t->shaped.
static uint32_t shape_run(UiText *t, const SizedFont *base, const SizedFont *f, const uint8_t *s, uint32_t len,
                          uint32_t from, uint32_t to, uint32_t chars, const char *lang, hb_direction_t dir, uint32_t n, bool *whole) {
    uint32_t off = t->chars[from].off;
    uint32_t end = to < chars ? t->chars[to].off : len;
    hb_buffer_clear_contents(t->buf);
    hb_buffer_add_utf8(t->buf, (const char *)s, (int)len, off, (int)(end - off));
    hb_buffer_set_direction(t->buf, dir);
    hb_buffer_set_script(t->buf, t->chars[from].script);
    if (lang[0]) hb_buffer_set_language(t->buf, hb_language_from_string(lang, -1));
    hb_buffer_guess_segment_properties(t->buf);
    hb_shape(f->hb, t->buf, NULL, 0);
    unsigned int count = 0;
    const hb_glyph_info_t *info = hb_buffer_get_glyph_infos(t->buf, &count);
    const hb_glyph_position_t *pos = hb_buffer_get_glyph_positions(t->buf, &count);
    // Without memory for all of them, draw those that fit.
    uint32_t end_n = count > UINT32_MAX - n ? n : ensure_shaped(t, n + (uint32_t)count);
    if (end_n < n + count) *whole = false;
    float px = f->strike_scale > 0.0f ? f->strike_scale / 64.0f : 1.0f / 64.0f;
    for (unsigned int i = 0; i < count && n < end_n; i++) {
        t->shaped[n++] = (Shaped){
            .gid = info[i].codepoint, .cluster = info[i].cluster,
            .adv = (float)pos[i].x_advance * px,
            .dx = (float)pos[i].x_offset * px, .dy = (float)pos[i].y_offset * px,
            .slot = f == base ? 0u : (uint16_t)(f->key >> 16),
        };
    }
    return n;
}

static void reverse_shaped(Shaped *g, uint32_t a, uint32_t b) {
    while (a + 1u < b) {
        Shaped tmp = g[a];
        g[a] = g[b - 1u];
        g[b - 1u] = tmp;
        a++;
        b--;
    }
}

// Shapes 'len' bytes into t->shaped. Each character, with its marks, takes 'f' or else a font that
// has it, and each stretch of one font and script is shaped on its own. Clears '*whole' when memory ran
// out before the end.
static uint32_t shape_runs(UiText *t, SizedFont *f, const uint8_t *s, uint32_t len, bool *whole) {
    // HarfBuzz's UTF-8 entry points take int lengths; a run longer than int can hold is cut there.
    if (len > 0x7FFFFFFFu) len = 0x7FFFFFFFu;
    const char *lang = "";
    uint32_t end_at = len;
    uint32_t chars = read_chars(t, s, len, &lang, &end_at);
    if (end_at < len) *whole = false;
    len = end_at;
    bool rtl = chars > 0u && hb_script_get_horizontal_direction(t->chars[0].script) == HB_DIRECTION_RTL;
    hb_direction_t dir = rtl ? HB_DIRECTION_RTL : HB_DIRECTION_LTR;
    bool fixed_width = FT_IS_FIXED_WIDTH(f->ft) != 0;
    uint32_t n = 0, from = 0, runs = 0;
    SizedFont *run = NULL;
    for (uint32_t i = 0; i < chars;) {
        uint32_t j = i + 1u;
        // A joiner takes the character after it too, and a hand or a person takes its skin tone.
        while (j < chars && (extends(t->chars[j].cp) ||
                             (is_skin_tone(t->chars[j].cp) && takes_skin_tone(t->chars[j - 1u].cp)))) {
            j += t->chars[j].cp == 0x200Du && j + 1u < chars ? 2u : 1u;
        }
        const Char *c = &t->chars[i];
        // An emoji takes a color font even when a text font has it. Anything else takes one only
        // when no text font does.
        SizedFont *want = NULL;
        if (wants_emoji(c, j - i)) {
            touch_font(t, run);
            want = fallback_font(t, f, c->cp, lang, true);
        }
        if (!want && covers(f, c, j - i)) want = f;
        if (!want && run && !fixed_width && run->strike_scale == 0.0f && covers(run, c, j - i)) want = run;
        if (!want && !ignorable(c->cp)) {
            touch_font(t, run);
            want = fallback_font(t, f, c->cp, lang, false);
            if (!want) want = fallback_font(t, f, c->cp, lang, true);
        }
        if (!want) want = f;
        if (run && (want != run || c->script != t->chars[from].script)) {
            uint32_t before = n;
            n = shape_run(t, f, run, s, len, from, i, chars, lang, dir, n, whole);
            if (rtl) t->chars[runs++].run_len = n - before;
            from = i;
        }
        run = want;
        i = j;
    }
    if (run) {
        uint32_t before = n;
        n = shape_run(t, f, run, s, len, from, chars, chars, lang, dir, n, whole);
        if (rtl) t->chars[runs++].run_len = n - before;
    }
    if (rtl && runs > 1u) {
        reverse_shaped(t->shaped, 0u, n);
        uint32_t at = 0u;
        for (uint32_t r = runs; r-- > 0u;) {
            uint32_t block = t->chars[r].run_len;
            reverse_shaped(t->shaped, at, at + block);
            at += block;
        }
    }
    return n;
}

// Shapes 'len' bytes; a glyph 'f' lacks comes from a fallback face. Answers the glyph count
// and, through width_px, their whole advance, and returns the glyphs in *out_glyphs.
static uint32_t shape(UiText *t, SizedFont *f, const uint8_t *s, uint32_t len, float *width_px, const Shaped **out_glyphs) {
    if (!s || len == 0u) {
        *width_px = 0.0f;
        *out_glyphs = t->shaped;
        return 0u;
    }
    bool cacheable = len <= SHAPE_CACHE_MAX_BYTES;
    uint64_t key_hash = 0uLL;
    ShapeEntry *victim = NULL;
    if (cacheable) {
        key_hash = hash_shape_key(f->key, s, len);
        ShapeEntry *set = &t->shapes[(key_hash & (SHAPE_CACHE_SETS - 1u)) * SHAPE_CACHE_WAYS];
        for (uint32_t way = 0; way < SHAPE_CACHE_WAYS; way++) {
            if (set[way].used && set[way].hash == key_hash && set[way].font_key == f->key && set[way].byte_len == len &&
                memcmp(shape_entry_bytes(&set[way]), s, (size_t)len) == 0) {
                set[way].last_use = ++t->clock;
                *width_px = set[way].width_px;
                *out_glyphs = set[way].glyph_count > 0u ? shape_entry_glyphs(&set[way]) : t->shaped;
                return set[way].glyph_count;
            }
            if (!set[way].used) {
                if (!victim || victim->used) victim = &set[way];
            } else if (!victim || (victim->used && set[way].last_use < victim->last_use)) {
                victim = &set[way];
            }
        }
    }
    bool whole = true;
    uint32_t n = shape_runs(t, f, s, len, &whole);
    float w = 0.0f;
    for (uint32_t i = 0; i < n; i++) w += t->shaped[i].adv;
    *width_px = w;
    if (cacheable && victim && n <= SHAPE_CACHE_MAX_GLYPHS && whole) {
        size_t glyph_bytes = (size_t)n * sizeof(Shaped);
        size_t total = glyph_bytes + (size_t)len;
        void *raw = malloc(total);
        if (raw) {
            if (n > 0u) memcpy(raw, t->shaped, glyph_bytes);
            memcpy((uint8_t *)raw + glyph_bytes, s, (size_t)len);
            free(victim->buf);
            *victim = (ShapeEntry){
                .hash = key_hash, .last_use = ++t->clock,
                .font_key = f->key,
                .byte_len = len, .glyph_count = n, .width_px = w,
                .buf = raw, .used = true,
            };
            *out_glyphs = n > 0u ? shape_entry_glyphs(victim) : t->shaped;
            return n;
        }
    }
    *out_glyphs = t->shaped;
    return n;
}

typedef struct {
    blood_f16x4 color;
    uint32_t    clip_ix;
    GlyphInst  *out;
    uint32_t    n;
    uint32_t    cap;
    // The run's TextRun.shift in pixels and its TextRun.loose: zero for a run at rest.
    float       shift_x, shift_y, loose, zoom, zoom_y;
} Emit;

static void emit_glyph(UiText *t, Emit *em, SizedFont *f, uint32_t gid, float gx, float base_px, float dy) {
    if (em->n >= em->cap || !isfinite(gx) || !isfinite(base_px) || !isfinite(dy)) return;
    // A color bitmap is not moved by parts of a pixel.
    bool color = f->strike_scale > 0.0f;
    bool single_bin = color || (f->key & 0xFFFFu) > GLYPH_SINGLE_BIN_PX * 4u;
    float fl = single_bin ? roundf(gx) : floorf(gx);
    uint32_t subbin = single_bin ? 0u : ((uint32_t)floorf((gx - fl) * 4.0f) & 3u);
    const GlyphEntry *e = raster(t, f, gid, subbin);
    if (!e || e->w == 0 || e->h == 0) return;
    float inv = 1.0f / (float)UI_ATLAS_DIM;
    GlyphInst *g = &em->out[em->n++];
    // At rest a glyph is the raster of its quarter-pixel bin on a whole pixel, and its baseline is
    // on a whole pixel. A run in motion is that same raster moved by its shift, between pixels
    // (glyph_fs), plus the share of the rest's rounding it has let go of.
    float snap_y = roundf(base_px - dy);
    g->pos = (blood_f32x2){ fl + (float)e->bx, snap_y - (float)e->by };
    if (em->shift_x != 0.0f || em->shift_y != 0.0f || em->loose != 0.0f) {
        g->pos = (blood_f32x2){
            g->pos[0] + em->shift_x + em->loose * (gx - fl - 0.25f * (float)subbin),
            g->pos[1] + em->shift_y + em->loose * (base_px - dy - snap_y),
        };
    }
    if (em->zoom != 1.0f || em->zoom_y != 1.0f) {
        g->pos = (blood_f32x2){ g->pos[0] * em->zoom, g->pos[1] * em->zoom_y };
    }
    g->color = em->color;
    g->size = (blood_f16x2){ (_Float16)(e->w * em->zoom), (_Float16)(e->h * em->zoom_y) };
    g->uv_pos = (blood_f16x2){ (_Float16)((float)e->x * inv), (_Float16)((float)e->y * inv) };
    g->uv_size = (blood_f16x2){ (_Float16)((float)(color ? e->w * 4u : e->w) * inv), (_Float16)((float)e->h * inv) };
    // A color glyph keeps its own colors, so its polarity bits say what it is instead.
    g->clip_ix = color ? em->clip_ix | UI_GLYPH_COLOR : em->clip_ix;
}

// Shaped glyphs [i0, i1) from pen x_px on the baseline base_px.
static void emit_range(UiText *t, Emit *em, SizedFont *f, const Shaped *shaped, uint32_t i0, uint32_t i1, float x_px, float base_px) {
    float pen = x_px;
    uint32_t px_q4 = f->key & 0xFFFFu;
    for (uint32_t i = i0; i < i1; i++) {
        const Shaped *g = &shaped[i];
        SizedFont *own = f;
        if (g->slot) {
            touch_font(t, f);
            own = sized_font(t, g->slot, px_q4);
        }
        if (own) emit_glyph(t, em, own, g->gid, pen + g->dx, base_px, g->dy);
        pen += g->adv;
    }
}

static void emit_line(UiText *t, Emit *em, SizedFont *f, const uint8_t *s, uint32_t len, const TextRun *tr) {
    float sc = t->scale;
    float box_x = tr->rect[0] * sc, box_w = tr->rect[2] * sc;
    float tw = 0.0f;
    const Shaped *shaped = NULL;
    uint32_t n = shape(t, f, s, len, &tw, &shaped);
    uint32_t keep = n;
    uint32_t ell = 0;
    if (tw > (tr->rect[2] + 1.0f) * sc && tr->rect[2] > 20.0f) {
        // Too wide: as many glyphs as fit beside an ellipsis, then the ellipsis.
        float ell_adv = 0.0f;
        ell = FT_Get_Char_Index(f->ft, 0x2026u);
        if (ell && FT_Load_Glyph(f->ft, ell, UI_TEXT_LOAD_FLAGS) == 0) ell_adv = (float)f->ft->glyph->advance.x / 64.0f;
        float w = 0.0f;
        keep = 0;
        while (keep < n && w + shaped[keep].adv <= box_w - ell_adv) w += shaped[keep++].adv;
        tw = w + ell_adv;
    }
    float ox = box_x;
    uint8_t al = tr->align & 0x03u;
    if (al == 1 && tw < box_w) ox += (box_w - tw) * 0.5f;
    else if (al == 2 && tw < box_w) ox += box_w - tw;
    float base = ((tr->align & UI_RUN_TRIM_CAP) != 0u && f->cap_px > 0.0f)
        ? (tr->rect[1] * sc + (tr->rect[3] * sc + f->cap_px) * 0.5f)
        : (tr->rect[1] * sc + (tr->rect[3] * sc + f->ascent_px - f->descent_px) * 0.5f);
    emit_range(t, em, f, shaped, 0, keep, ox, base);
    if (keep < n && ell) {
        float pen = ox;
        for (uint32_t i = 0; i < keep; i++) pen += shaped[i].adv;
        emit_glyph(t, em, f, ell, pen, base, 0.0f);
    }
}

// A run taller than 2.2 lines: each paragraph wrapped greedily at its spaces.
static void emit_wrapped(UiText *t, Emit *em, SizedFont *f, const uint8_t *s, uint32_t len, const TextRun *tr) {
    float sc = t->scale;
    float box_x = tr->rect[0] * sc, box_w = tr->rect[2] * sc;
    float bottom = (tr->rect[1] + tr->rect[3]) * sc;
    float pitch = f->line_px;
    float base = tr->rect[1] * sc + pitch - f->descent_px;
    uint32_t lines = 0;
    uint32_t p0 = 0;
    while (p0 <= len) {
        uint32_t p1 = p0;
        while (p1 < len && s[p1] != '\n') p1++;
        float pw = 0.0f;
        const Shaped *shaped = NULL;
        uint32_t n = p1 > p0 ? shape(t, f, s + p0, p1 - p0, &pw, &shaped) : 0u;
        uint32_t start = 0;
        do {
            if (base + f->descent_px > bottom + 0.5f || lines >= MAX_LINES) return;
            float w = 0.0f;
            uint32_t i = start, brk = UINT32_MAX;
            while (i < n) {
                float a = shaped[i].adv;
                bool space = s[p0 + shaped[i].cluster] == ' ';
                if (w + a > box_w && i > start) {
                    // HostText.wrap consumes the first space if none in this run fit.
                    if (space && brk != i - 1u) brk = i;
                    break;
                }
                if (space) brk = i;
                w += a;
                i++;
            }
            uint32_t end = i, next = i;
            if (i < n && brk != UINT32_MAX && brk > start) { end = brk; next = brk + 1; }
            emit_range(t, em, f, shaped, start, end, box_x, base);
            lines++;
            base += pitch;
            start = next;
        } while (start < n);
        if (p1 >= len) break;
        p0 = p1 + 1;
    }
}

uint32_t ui_text_shape(
    UiText *t,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay,
    GlyphInst *out, uint32_t start, uint32_t cap,
    ClipRect *clips, uint32_t *clip_count, uint32_t clip_cap, uint32_t frame_clips
) {
    return ui_text_shape_band(t, runs, run_count, text_bytes, text_len, overlay,
        out, start, cap, clips, clip_count, clip_cap, frame_clips, -1);
}

uint32_t ui_text_shape_band(
    UiText *t,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay,
    GlyphInst *out, uint32_t start, uint32_t cap,
    ClipRect *clips, uint32_t *clip_count, uint32_t clip_cap, uint32_t frame_clips,
    int32_t want_band
) {
    if (!t || !runs || !text_bytes || !out || want_band > (int32_t)UI_MAX_DRAW_BAND) return 0;
    Emit em = { .out = out, .n = start, .cap = cap };
    for (uint32_t i = 0; i < run_count; i++) {
        const TextRun *tr = &runs[i];
        if (((tr->align & UI_RUN_OVERLAY) != 0) != overlay) continue;
        if (want_band >= 0 && ui_run_band(tr) != (uint32_t)want_band) continue;
        // size_milli == 0 encodes a non-positive/NaN/Inf point size: draw zero pixels.
        if (tr->size_milli == 0u) continue;
        if (tr->byte_len == 0 || (uint64_t)tr->byte_off + (uint64_t)tr->byte_len > text_len) continue;
        if (!isfinite(tr->rect[0]) || !isfinite(tr->rect[1]) || !isfinite(tr->rect[2]) || !isfinite(tr->rect[3])) continue;
        if (!(tr->rect[2] > 1.0f) || !(tr->rect[3] > 1.0f) || tr->rgba[3] == 0) continue;

        // A run in motion is drawn TextRun.shift points from its rect.
        float shift_x = isfinite(tr->shift[0]) ? tr->shift[0] : 0.0f;
        float shift_y = isfinite(tr->shift[1]) ? tr->shift[1] : 0.0f;
        em.shift_x = shift_x * t->scale;
        em.shift_y = shift_y * t->scale;
        em.loose = isfinite(tr->loose) ? fminf(fmaxf(tr->loose, 0.0f), 1.0f) : 0.0f;

        bool clip_indexed = (tr->align & UI_RUN_CLIP_INDEX) != 0u;
        bool banded = (tr->align & (UI_RUN_BANDED | UI_RUN_CLIP_INDEX)) == (UI_RUN_BANDED | UI_RUN_CLIP_INDEX);
        ClipRect ref_clip = { { 0.0f, 0.0f, 0.0f, 0.0f }, { 0.0f, 0.0f, 0.0f, 0.0f } };
        bool has_ref = false;
        // Glyphs are clipped to the run's rect, where it is drawn, cut by its clip when it has one.
        float cx = tr->rect[0] + shift_x, cy = tr->rect[1] + shift_y, cw = tr->rect[2], ch = tr->rect[3];
        if (clip_indexed) {
            uint32_t ref_ix = 0u;
            memcpy(&ref_ix, &tr->clip, sizeof(ref_ix));
            if (!(banded && ref_ix == UI_NO_CLIP)) {
                if (!clips || ref_ix >= frame_clips || ref_ix >= clip_cap) continue;
                ref_clip = clips[ref_ix];
                if (!isfinite(ref_clip.rect[0]) || !isfinite(ref_clip.rect[1]) ||
                    !isfinite(ref_clip.rect[2]) || !isfinite(ref_clip.rect[3])) continue;
                if (ref_clip.rect[0] != 0.0f || ref_clip.rect[1] != 0.0f || ref_clip.rect[2] != 0.0f || ref_clip.rect[3] != 0.0f) {
                    float x0 = fmaxf(cx, ref_clip.rect[0]), y0 = fmaxf(cy, ref_clip.rect[1]);
                    float x1 = fminf(cx + cw, ref_clip.rect[0] + ref_clip.rect[2]), y1 = fminf(cy + ch, ref_clip.rect[1] + ref_clip.rect[3]);
                    cx = x0; cy = y0; cw = fmaxf(0.0f, x1 - x0); ch = fmaxf(0.0f, y1 - y0);
                    has_ref = true;
                }
            }
        } else if (tr->clip[0] != 0.0f || tr->clip[1] != 0.0f || tr->clip[2] != 0.0f || tr->clip[3] != 0.0f) {
            if (!isfinite(tr->clip[0]) || !isfinite(tr->clip[1]) ||
                !isfinite(tr->clip[2]) || !isfinite(tr->clip[3])) continue;
            float x0 = fmaxf(cx, tr->clip[0]), y0 = fmaxf(cy, tr->clip[1]);
            float x1 = fminf(cx + cw, tr->clip[0] + tr->clip[2]), y1 = fminf(cy + ch, tr->clip[1] + tr->clip[3]);
            cx = x0; cy = y0; cw = fmaxf(0.0f, x1 - x0); ch = fmaxf(0.0f, y1 - y0);
        }
        if (!isfinite(cx) || !isfinite(cy) || !(cw > 0.5f) || !(ch > 0.5f)) continue;
        // Every text run requires a clip slot; fail closed (drop) when the clip table is full.
        if (!clips || !clip_count || *clip_count >= clip_cap) continue;
        SizedFont *f = get_font(t, tr->face, tr->size_milli);
        if (!f) continue;
        uint32_t slot = (*clip_count)++;
        float clip_y = cy, clip_h = ch;
        uint32_t clip_ix = slot;
        bool has_fade_rect = clip_indexed
            ? (has_ref && ref_clip.rect[2] > 0.0f && ref_clip.rect[3] > 0.0f)
            : (tr->clip[2] > 0.0f && tr->clip[3] > 0.0f);
        if (isfinite(tr->fade_y) && tr->fade_y > 0.0f && has_fade_rect) {
            uint32_t feather = (uint32_t)lrintf(fminf(255.0f, tr->fade_y) * 64.0f) & 0x3FFFu;
            clip_ix |= feather << 16;
            clip_y = clip_indexed ? ref_clip.rect[1] : tr->clip[1];
            clip_h = clip_indexed ? ref_clip.rect[3] : tr->clip[3];
        }
        if (has_ref) {
            clips[slot] = ui_clip_intersect_aabb(ref_clip, cx, clip_y, cw, clip_h);
        } else {
            clips[slot] = (ClipRect){
                .rect = { cx, clip_y, cw, clip_h },
                .radii = { 0.0f, 0.0f, 0.0f, 0.0f },
            };
        }
        uint32_t pol = (tr->align & UI_RUN_ON_LIGHT) ? 1u : ((tr->align & UI_RUN_ON_DARK) ? 2u : 0u);
        em.clip_ix = clip_ix | (pol << 30);
        float a = (float)tr->rgba[3] / 255.0f;
        em.color = (blood_f16x4){
            (_Float16)(srgb_to_lin(tr->rgba[0]) * a), (_Float16)(srgb_to_lin(tr->rgba[1]) * a),
            (_Float16)(srgb_to_lin(tr->rgba[2]) * a), (_Float16)a,
        };
        const uint8_t *s = text_bytes + tr->byte_off;
        em.zoom = ui_run_scale(tr);
        em.zoom_y = ui_run_scale_y(tr, em.zoom);
        TextRun natural;
        if (em.zoom != 1.0f || em.zoom_y != 1.0f) {
            natural = ui_natural_run_xy(tr, em.zoom, em.zoom_y);
            tr = &natural;
            em.loose = 1.0f;
            em.shift_x /= em.zoom;
            em.shift_y /= em.zoom_y;
        }
        float size_pt = (float)tr->size_milli / 16.0f;
        if ((tr->align & UI_RUN_TRIM_CAP) == 0u && tr->rect[3] > size_pt * 2.2f) emit_wrapped(t, &em, f, s, tr->byte_len, tr);
        else emit_line(t, &em, f, s, tr->byte_len, tr);
    }
    return em.n - start;
}

bool ui_text_take_dirty(UiText *t, uint32_t *y0, uint32_t *y1) {
    if (!t || t->dirty_y1 <= t->dirty_y0) return false;
    *y0 = t->dirty_y0;
    *y1 = t->dirty_y1 > UI_ATLAS_DIM ? UI_ATLAS_DIM : t->dirty_y1;
    t->dirty_y0 = UI_ATLAS_DIM;
    t->dirty_y1 = 0;
    return true;
}

const uint8_t *ui_text_atlas(const UiText *t) {
    return t ? t->atlas : NULL;
}

float ui_text_line_width(const char *path, int index, uint32_t px_q4, const uint8_t *text, uint32_t len) {
    // Shapes only, and never draws, so it shares no state with the host that does.
    static UiText *t;
    if (!t && !(t = ui_text_create(1.0f))) return 0.0f;
    uint32_t i = extra_slot(t, path, index);
    if (i == NO_EXTRA) return 0.0f;
    SizedFont *f = sized_font(t, UI_FACE_SLOTS + i, px_q4);
    float width = 0.0f;
    const Shaped *shaped = NULL;
    if (f) shape(t, f, text, len, &width, &shaped);
    return width;
}

// Matches ui.engine.size_pt_to_milli in pkg/ui/gpu/abi.blood for finite sizes; invalid/non-finite sizes return 0.
static uint16_t ft_size_milli(float size_pt) {
    if (!(size_pt > 0.0f) || !isfinite(size_pt)) return 0u;
    if (size_pt >= 4095.9375f) return 65535u;
    long long sm = llround((double)size_pt * 16.0);
    if (sm < 1) sm = 1;
    return (uint16_t)sm;
}

bool ui_text_font_metrics(UiText *t, float size_pt, uint32_t face, float out[4]) {
    if (!t || !out) return false;
    uint16_t sm = ft_size_milli(size_pt);
    if (sm == 0u) return false;
    // Clamp out-of-range face slots to 0 so that none names an extra face.
    uint32_t slot = face < UI_FACE_SLOTS ? face : 0u;
    SizedFont *f = get_font(t, slot, sm);
    if (!f) return false;
    float sc = (isfinite(t->scale) && t->scale > 0.0f) ? t->scale : 1.0f;
    float asc = f->ascent_px / sc;
    float desc = fmaxf(f->descent_px / sc, 0.0f);
    float line = fmaxf(f->line_px / sc, asc + desc);
    float lead = fmaxf(line - asc - desc, 0.0f);
    float cap = fmaxf(f->cap_px / sc, 0.0f);
    if (!isfinite(asc) || !(asc > 0.0f) || !isfinite(desc) || !isfinite(lead) || !isfinite(cap)) {
        return false;
    }
    out[0] = asc;
    out[1] = desc;
    out[2] = lead;
    out[3] = cap;
    return true;
}

#else
#include <errno.h>

UiText *ui_text_create(float scale) {
    (void)scale;
    errno = ENOSYS;
    return NULL;
}

void ui_text_destroy(UiText *t) {
    (void)t;
}

void ui_text_set_scale(UiText *t, float scale) {
    (void)t; (void)scale;
}

bool ui_text_begin_frame(UiText *t) {
    (void)t;
    return false;
}

long ui_text_face_index(char *spec) {
    (void)spec;
    return 0;
}
bool ui_text_register_face(UiText *t, uint32_t face, const uint8_t *spec, uint64_t spec_len, uint32_t weight) {
    (void)t; (void)face; (void)spec; (void)spec_len; (void)weight;
    errno = ENOSYS;
    return false;
}

uint32_t ui_text_shape(
    UiText *t,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay,
    GlyphInst *out, uint32_t start, uint32_t cap,
    ClipRect *clips, uint32_t *clip_count, uint32_t clip_cap, uint32_t frame_clips
) {
    return ui_text_shape_band(t, runs, run_count, text_bytes, text_len, overlay,
        out, start, cap, clips, clip_count, clip_cap, frame_clips, -1);
}

uint32_t ui_text_shape_band(
    UiText *t,
    const TextRun *runs, uint32_t run_count,
    const uint8_t *text_bytes, uint64_t text_len,
    bool overlay,
    GlyphInst *out, uint32_t start, uint32_t cap,
    ClipRect *clips, uint32_t *clip_count, uint32_t clip_cap, uint32_t frame_clips,
    int32_t want_band
) {
    (void)t; (void)runs; (void)run_count; (void)text_bytes; (void)text_len;
    (void)overlay; (void)out; (void)start; (void)cap;
    (void)clips; (void)clip_count; (void)clip_cap; (void)frame_clips; (void)want_band;
    errno = ENOSYS;
    return 0;
}

bool ui_text_take_dirty(UiText *t, uint32_t *y0, uint32_t *y1) {
    (void)t; (void)y0; (void)y1;
    errno = ENOSYS;
    return false;
}

const uint8_t *ui_text_atlas(const UiText *t) {
    (void)t;
    errno = ENOSYS;
    return NULL;
}

bool ui_text_font_metrics(UiText *t, float size_pt, uint32_t face, float out[4]) {
    (void)t; (void)size_pt; (void)face; (void)out;
    errno = ENOSYS;
    return false;
}
#endif
