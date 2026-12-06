#ifndef LIBDMVIEW_PRIVATE_H
#define LIBDMVIEW_PRIVATE_H

#include "dmod.h"
#include "libdmview.h"

#define VIEW_MAGIC          0x444D5657u     /* 'DMVW' */
#define MAX_BOX_DEPTH       32u
#define MAX_CALL_DEPTH      8u
#define MAX_STEPS           1000000u        /* Instructions per run - stops a runaway loop */
#define ROOT                (-1)

/* Runtime flags of a box, next to the DMV_BOX_* bits from the file */
#define BOXF_VISIBLE        0x10u           /* Reached by the last draw */
#define BOXF_DIRTY          0x20u           /* Has to be redrawn */
#define BOXF_GEOMETRY_VAR   0x40u           /* Position or size comes from a variable */
#define BOXF_TRANSLUCENT    0x80u           /* It or a box around it has an OPACITY: never opaque */

/* Dependency bits of the built-in word (after the variable words) */
#define DEP_PRESSED         0x01u
#define DEP_SCROLL          0x02u
#define DEP_FOCUSED         0x04u
#define DEP_CONTACTS        0x08u

/* Little-endian access; the code is 4-byte aligned in memory, operands at
 * their natural alignment, so these compile to plain loads on LE cores. */
static inline uint16_t rd16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t rd32(const uint8_t* p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/** Half-open rectangle in surface coordinates. */
typedef struct
{
    int32_t x0, y0, x1, y1;
} rect_t;

static inline bool rect_empty(const rect_t* r) { return r->x1 <= r->x0 || r->y1 <= r->y0; }

static inline rect_t rect_and(rect_t a, const rect_t* b)
{
    if (b->x0 > a.x0) a.x0 = b->x0;
    if (b->y0 > a.y0) a.y0 = b->y0;
    if (b->x1 < a.x1) a.x1 = b->x1;
    if (b->y1 < a.y1) a.y1 = b->y1;
    return a;
}

static inline void rect_add(rect_t* to, const rect_t* r)
{
    if (rect_empty(r))
        return;
    if (rect_empty(to))
    {
        *to = *r;
        return;
    }
    if (r->x0 < to->x0) to->x0 = r->x0;
    if (r->y0 < to->y0) to->y0 = r->y0;
    if (r->x1 > to->x1) to->x1 = r->x1;
    if (r->y1 > to->y1) to->y1 = r->y1;
}

/* ---- Pixels ---- */

/* A channel of 8 bits to 5 / 6 and back, each to the nearest level (x * 31 / 255 rounded, without a division); a level back to
 * 8 bits with its bits repeated (31 -> 255, 1 -> 8): truncating both ways took every blend a level down, a faint translucent
 * layer (a shadow) a whole visible step */
static inline uint32_t pack5(uint32_t x) { return (x * 249u + 1014u) >> 11; }
static inline uint32_t pack6(uint32_t x) { return (x * 253u + 505u) >> 10; }
static inline uint32_t expand5(uint32_t v) { return (v << 3) | (v >> 2); }
static inline uint32_t expand6(uint32_t v) { return (v << 2) | (v >> 4); }

static inline uint16_t to_rgb565(uint32_t c)
{
    return (uint16_t)((pack5((c >> 16) & 0xFFu) << 11) | (pack6((c >> 8) & 0xFFu) << 5) | pack5(c & 0xFFu));
}

/* (src * a + dst * (255 - a)) / 255 for one channel */
static inline uint32_t mix(uint32_t src, uint32_t dst, uint32_t a)
{
    uint32_t x = src * a + dst * (255u - a) + 128u;
    return (x + (x >> 8)) >> 8;
}

static inline uint16_t blend565(uint16_t d, uint32_t color)
{
    uint32_t a = color >> 24;
    uint32_t dr = expand5((d >> 11) & 0x1Fu), dg = expand6((d >> 5) & 0x3Fu), db = expand5(d & 0x1Fu);
    return (uint16_t)((pack5(mix((color >> 16) & 0xFFu, dr, a)) << 11) |
                      (pack6(mix((color >> 8) & 0xFFu, dg, a)) << 5) | pack5(mix(color & 0xFFu, db, a)));
}

static inline uint32_t blend8888(uint32_t d, uint32_t color)
{
    uint32_t a = color >> 24;
    return 0xFF000000u | (mix((color >> 16) & 0xFFu, (d >> 16) & 0xFFu, a) << 16) |
           (mix((color >> 8) & 0xFFu, (d >> 8) & 0xFFu, a) << 8) | mix(color & 0xFFu, d & 0xFFu, a);
}

#define DITHER_LEVELS       16u             /* Thresholds of the 4x4 Bayer matrix */

/* ---- Gradients ---- */

#define GRADIENT_STEPS      256u            /* Palette entries of a gradient */
#define GRADIENT_NO_LUT     0xFFu           /* lut_format: palette not built yet */

/** A gradient of the view, with its palette. */
typedef struct
{
    uint8_t     kind;               /* DMV_GRADIENT_* */
    uint8_t     count;              /* Stops */
    uint16_t    first;              /* First stop in the view's stop table */
    int16_t     param[4];
    bool        opaque;             /* Every stop opaque: written without blending */
    uint8_t     lut_format;         /* Pixel format `lut` was built for, GRADIENT_NO_LUT */
    uint32_t    lut[GRADIENT_STEPS];    /* 0xAARRGGBB */
    uint16_t*   dither;             /* Opaque on RGB565: every entry dithered with each threshold
                                     * of the 4x4 Bayer matrix, [row][entry][column]; NULL otherwise */
} grad_t;

/**
 * What a shape is drawn with: a color, or a gradient placed on the shape's
 * rectangle. Gradient positions are 16.16 fixed point, x and y relative to
 * the shape's origin (ox, oy):
 *  - linear: palette index = a0 + x * ax + y * ay;
 *  - radial: u = a0 + x * ax, v = b0 + y * by (1.0 = the radius),
 *    palette index = sqrt(u^2 + v^2) * 256.
 */
typedef struct
{
    uint32_t        color;          /* 0xAARRGGBB, when grad is NULL - its alpha includes `alpha` */
    const grad_t*   grad;
    uint32_t        alpha;          /* Opacity of the box drawn in, 0 ... 255 */
    int32_t         ox, oy;         /* Origin of the shape the gradient is placed on */
    int32_t         a0, ax, ay;     /* At the middle of the pixel at ox, oy */
    int32_t         b0, by;
} paint_t;

/* ---- Fonts ---- */

#define FONT_ASCII_FIRST    0x20u
#define FONT_ASCII_COUNT    95u             /* U+0020 ... U+007E */
#define FONT_NO_GLYPH       0xFFFFu

/** A font file (.dmvf), loaded once and shared by every view that uses it. */
typedef struct font_file
{
    struct font_file*   next;
    char*               path;
    uint32_t            refs;
    uint8_t*            data;               /* The whole file */
    const uint8_t*      glyphs;             /* dmvf_glyph_t records */
    const uint8_t*      bitmaps;
    uint32_t            count;
    uint16_t            line_height;
    int16_t             ascent;
    uint16_t            fallback;           /* Glyph of '?', FONT_NO_GLYPH */
    uint16_t            ascii[FONT_ASCII_COUNT];    /* Glyph of each ASCII character, FONT_NO_GLYPH */
} font_file_t;

/** A font of a view: a font file, or the built-in 8x8 font magnified. */
typedef struct
{
    font_file_t*        file;               /* NULL: the built-in font */
    uint8_t             scale;              /* Magnification of the built-in font */
} font_t;

/* ---- Images ---- */

/** An image file (.dmvi), loaded once and shared by every view that shows it. */
typedef struct image
{
    struct image*       next;
    char*               path;
    uint32_t            refs;
    uint8_t             state;              /* IMAGE_*: what its file gave (under the images' lock) */
    bool                reading;            /* IMAGE_LOADING: the loader thread reads it now */
    bool                stale;              /* RELOAD: no longer found, freed by its last user */
    bool                opaque;             /* Every pixel opaque: copied without blending */
    uint8_t             format;             /* dmvi_format_t */
    uint16_t            width, height;
    uint32_t            stride, alpha_stride;
    uint8_t*            data;               /* The whole file */
    uint8_t*            raw;                /* What was allocated for it (the pixels are aligned to IMAGE_ALIGN) */
    const uint8_t*      pixels;
    const uint8_t*      alpha;              /* RGB565A8 */
    uint32_t*           palette;            /* I8: DMVI_PALETTE_MAX colors, the missing ones transparent */
} image_t;

#define IMAGE_LOADING       0u                  /* Its file is read by the loader thread: nothing to draw yet */
#define IMAGE_READY         1u
#define IMAGE_FAILED        2u                  /* Not loadable: nothing to draw */

/** What one IMAGE / ICON instruction of a view shows. */
typedef struct
{
    uint32_t            pc;                 /* Byte offset of the instruction */
    char*               source;             /* Its path operand as last drawn, NULL before */
    image_t*            image;              /* NULL: not loadable */
    int32_t             box;                /* Box it was last drawn in */
    bool                waiting;            /* Drawn while its image was loading: redrawn when it is not */
} image_slot_t;

/** A box at run time. Geometry is what its last draw found. */
typedef struct
{
    uint16_t    begin;              /* Code word offset of BOX */
    uint16_t    end;                /* ... of END */
    int16_t     parent;             /* Box index, ROOT */
    uint8_t     flags;              /* DMV_BOX_* | BOXF_* */
    uint8_t     scroll_flags;       /* DMV_SCROLL_* when the box scrolls */
    rect_t      bounds;             /* Absolute */
    rect_t      clip;               /* What of it is on the screen: bounds and the parent's clip */
    int32_t     parent_ox;          /* Origin of the parent's content */
    int32_t     parent_oy;
    rect_t      parent_clip;        /* What of the parent is on the screen */
    int32_t     sx, sy;             /* Scroll offset */
    int32_t     cw, ch;             /* Scrolled content size */
    uint16_t    handlers[DMV_EVENT_COUNT];  /* Label word offsets, DMV_NONE */
    bool        scrolled;           /* Its offset changed: SCROLLED due (view_fire_scrolled()) */
    uint8_t     seen;               /* Its opacity times the boxes' around it, as last drawn: 0 - not seen, takes no contact */
} rbox_t;

/** One level of box nesting while executing. */
typedef struct
{
    int32_t     ox, oy;             /* Origin of the content */
    rect_t      clip;               /* Where drawing goes - also limited to the area being redrawn */
    rect_t      view_clip;          /* What of the box is on the screen at all */
    int32_t     box;                /* Box index, ROOT */
    uint32_t    alpha;              /* Opacity: the boxes' OPACITY multiplied, 255 */
} frame_t;

typedef struct
{
    uint8_t     kind;
    uint8_t     arg;
    uint16_t    label;
    uint32_t    value;
    uint32_t    due;                /* .timer: next run, in view time */
} item_t;

struct libdmview
{
    uint32_t        magic;

    /* From the file */
    uint8_t*        code;           /* Instructions */
    uint32_t        code_size;
    uint8_t*        strings;        /* String table: offsets, then the texts */
    uint32_t        string_count;
    uint16_t        width, height;
    uint16_t        entry;
    uint16_t        longpress_ms;
    uint32_t        var_count;
    dmv_var_t*      vars;
    uint32_t        font_count;
    font_t*         fonts;
    uint32_t        box_count;
    rbox_t*         boxes;
    uint32_t        item_count;
    item_t*         items;
    uint32_t        gradient_count;
    grad_t*         gradients;
    dmv_stop_t*     stops;

    /* Variables */
    int32_t*        ints;           /* Integer values (string variables unused) */
    char**          strs;           /* Buffer of each string variable, NULL for integers */

    /* Dependencies: per box (and the root, last row) the variables it read
     * while drawing - var_count bits, then one word of DEP_* bits. And per
     * bit, the rows that have it: a change of a variable no box read (a
     * handler's temporary) looks at no row, the others stop at the last one. */
    uint32_t        dep_words;
    uint32_t*       deps;
    uint16_t*       dep_counts;     /* dep_words * 32 */

    /* Drawing */
    bool            full;           /* Everything has to be drawn */
    bool            has_backdrop;   /* Reads its fully composited background */
    bool            probing_backdrop; /* Find visible filters during the layout pass */
    rect_t          backdrop_bounds; /* Union of the visible filters' sampling areas */
    rect_t          render_clip;    /* Region reconstructed under the filters in this pass */
    uint32_t*       backdrop_pixels;
    size_t          backdrop_capacity;
    bool            preloaded;      /* The images of what is not shown yet were handed to the loader (exec_preload) */
    rect_t          damage;         /* An area to be drawn (libdmview_invalidate_rect()): empty when none */
    bool            any_dirty;
    bool            any_scrolled;       /* A box's SCROLLED due */
    int32_t         occluder;       /* A redraw of the root: the box that hides what is drawn before it, -1 */
    rect_t          occluder_clip;  /* The root's clip from that box on */
    const libdmview_surface_t* surface;
    uint16_t        surface_w, surface_h;
    void*           band_buf;           /* libdmview_render_banded(): where a band is drawn, its rows, who gets it */
    uint32_t        band_rows;
    libdmview_band_fn band_fn;
    bool            band_cull;          /* A band after the first: the boxes outside it are skipped, what the first one found is kept */
    void*           band_user;

    /* Execution */
    bool            drawing;        /* A draw pass - else a handler */
    int32_t         handler_box;    /* Box context of a handler */
    frame_t         frames[MAX_BOX_DEPTH + 1];
    uint32_t        depth;
    int32_t         ev[DMV_VAR_EV_KEY - DMV_VAR_EV_CONTACT + 1];

    /* Input */
    int32_t         captured;       /* Box holding the contact, ROOT for none */
    bool            down;
    bool            long_fired;
    uint8_t         primary_id;
    uint8_t         pinch_id;
    bool            pinch_active;
    bool            pinch_used;       /* Suppress click/long after a two-finger gesture */
    uint32_t        pinch_span;
    int32_t         pinch_dx, pinch_dy, pinch_cx, pinch_cy;
    int32_t         last_x, last_y;
    int32_t         start_x, start_y;   /* Where the contact went down */
    int32_t         scrolling;          /* The scroll box the contact drags (past .scrollslop), ROOT: none */
    int32_t         scroll_sx, scroll_sy;   /* Its offset when it took the contact over */
    uint16_t        scrollslop;         /* .scrollslop, px */
    uint32_t        press_ms;
    uint8_t         key_mods;       /* The modifiers libdmview_key() last told the application */
    uint32_t        buttons;
    bool            have_now;
    uint32_t        start_ms, now_ms;

    char*           goto_path;
    char*           goto_taken;

    /* The claim the view is attached to (libdmview_attach()), 0: none */
    uint32_t        claim;

    /* The events of a view that is no claim's (a view the service shows itself): the service takes them (libdmview_take_event()) */
    libdmview_event_t own_events[LIBDMVIEW_OWN_EVENTS];
    uint32_t        own_first, own_count;

    /* Images */
    char*           dir;            /* Directory of the view file - relative image paths start there */
    uint32_t        slot_count;
    image_slot_t*   slots;          /* One per IMAGE / ICON, by pc ascending */
    uint32_t        images_seen;    /* The loader's generation its slots were checked at (images_poll) */
};

/* validate.c */
dmv_status_t dmv_validate(const dmv_input_t* input, uint32_t* error_offset);

/* claims.c */
int         claims_init(void);
void        claims_deinit(void);
void        claims_publish(struct libdmview* v, uint32_t index);
void        claims_emit(struct libdmview* v, const char* name, int32_t value);
void        claims_apply(struct libdmview* v);
bool        claims_rent_startup_view(uint32_t rent, char* path);
bool        claims_rent_prepare(uint32_t rent, uint32_t claim);
void        claims_rent_presented(uint32_t rent, uint32_t claim);

/* fontfile.c */
int             fonts_init(void);
void            fonts_deinit(void);
void            font_resolve(const char* spec, const char* dir, font_t* font);
void            font_release(font_t* font);
const uint8_t*  font_glyph(const font_file_t* f, uint32_t codepoint);   /* dmvf_glyph_t, NULL if none */

/* image.c */
int             images_init(void);
void            images_deinit(void);
int             images_slots(struct libdmview* v);         /* Builds v->slots from the code */
void            images_free_slots(struct libdmview* v);
const image_t*  images_get(struct libdmview* v, uint32_t pc, const char* source);   /* NULL: nothing to draw */
void            images_reload(struct libdmview* v, const char* source);
void            images_poll(struct libdmview* v);          /* Redraws what waited for an image the loader read */
void            images_preload(struct libdmview* v, image_slot_t* sl, const char* source);  /* Read by the loader before it is shown */
void            exec_preload(struct libdmview* v);         /* Every image not drawn yet, to the loader */
void            draw_image(const libdmview_surface_t* s, const rect_t* clip, int32_t x, int32_t y, int32_t w, int32_t h,
                           const image_t* image, uint32_t alpha, uint8_t align);
void            draw_icon(const libdmview_surface_t* s, const rect_t* clip, int32_t x, int32_t y, int32_t w, int32_t h,
                          const image_t* image, const paint_t* paint, uint8_t align);

/* view.c */
const char* view_string(const struct libdmview* v, uint32_t index);
void        view_set_int(struct libdmview* v, uint32_t index, int32_t value);
void        view_set_string(struct libdmview* v, uint32_t index, const char* value);
void        view_append_string(struct libdmview* v, uint32_t index, const char* tail);
void        view_invalidate_deps(struct libdmview* v, uint32_t word, uint32_t bit);
void        view_mark_dirty(struct libdmview* v, int32_t box);

/* exec.c */
void        exec_handler(struct libdmview* v, int32_t box, uint16_t label);
void        exec_draw(struct libdmview* v, rect_t* changed);
bool        draw_backdrop(struct libdmview* v, const rect_t* box, const rect_t* output,
                          const rect_t* source, int32_t sigma, int32_t radius, uint32_t alpha, uint32_t tint);

/* draw.c - everything clipped to `clip`, drawn with a paint */
bool        draw_supported(uint8_t format);
void        draw_span(const libdmview_surface_t* s, int32_t y, int32_t x0, int32_t x1, uint32_t color);
void        draw_pixels(const libdmview_surface_t* s, int32_t y, int32_t x0, int32_t x1, uint32_t pixel);
void        draw_cover(const libdmview_surface_t* s, const paint_t* paint, int32_t x, int32_t y, uint32_t coverage);   /* 0 ... 255 */
void        draw_rect(const libdmview_surface_t* s, const rect_t* clip, int32_t x, int32_t y, int32_t w, int32_t h, const paint_t* paint);
void        draw_frame(const libdmview_surface_t* s, const rect_t* clip, int32_t x, int32_t y, int32_t w, int32_t h, int32_t t, const paint_t* paint);
void        draw_rrect(const libdmview_surface_t* s, const rect_t* clip, int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, const paint_t* paint);
void        draw_rframe(const libdmview_surface_t* s, const rect_t* clip, int32_t x, int32_t y, int32_t w, int32_t h, int32_t r, int32_t t, const paint_t* paint);
void        draw_circle(const libdmview_surface_t* s, const rect_t* clip, int32_t cx, int32_t cy, int32_t r, const paint_t* paint);
void        draw_ring(const libdmview_surface_t* s, const rect_t* clip, int32_t cx, int32_t cy, int32_t r, int32_t t, const paint_t* paint);
void        draw_line(const libdmview_surface_t* s, const rect_t* clip, int32_t x0, int32_t y0, int32_t x1, int32_t y1, int32_t t, const paint_t* paint);

/* gradient.c */
void        paint_gradient(paint_t* paint, grad_t* grad, const dmv_stop_t* stops, uint8_t format,
                           int32_t x, int32_t y, int32_t w, int32_t h);
void        gradient_span(const libdmview_surface_t* s, const paint_t* paint, int32_t y, int32_t x0, int32_t x1);
uint32_t    gradient_color(const paint_t* paint, uint8_t format, int32_t x, int32_t y);

/* font.c */
uint8_t     font_scale_for(const char* spec);
void        draw_text(const libdmview_surface_t* s, const rect_t* clip, int32_t x, int32_t y, int32_t w, int32_t h,
                      const char* text, const font_t* font, const paint_t* paint, uint8_t align);

/* exec.c: a scroll box's offset (clamped to its content) */
void    view_scroll_to(struct libdmview* v, uint16_t box, int32_t x, int32_t y);
void    view_fire_scrolled(struct libdmview* v);

#endif /* LIBDMVIEW_PRIVATE_H */
