#include "dmod.h"
#include "dmosi.h"
#include "libdmview.h"
#if DMVIEW_DMA
#include "dmdma_lease.h"
#endif
#include "libinput.h"
#include "libsystemd.h"
#include "dmvfs.h"
#include <errno.h>
#include <string.h>

/**
 * @brief dmview - the display service: shows a view on one display.
 *
 * Started per display by the device rule `[class=display] start=dmview@%name`
 * (configs/dmview.rules, dmdevfs reports every node answering
 * DMDRVI_IOCTL_GFX_GET_INFO) with the display's name and node path.
 *
 * The view shown is, in this order:
 *  1. the newest live claim of an application (libdmview_claim()),
 *  2. $DMVIEW_VIEWS/<display name>.dmv, if that file exists,
 *  3. $DMVIEW_DEFAULT.
 *
 * Input comes from libinput (the inputd services read the devices): a reader of
 * its own gets every event, each with the name of the friends_group of its device,
 * and the ones whose group is the display's are the display's - a touch panel's
 * state goes to the view, a keyboard's keys to the application that claimed the
 * display (see libdmview_key()). The display knows nothing of its inputs: no
 * matter when their drivers are configured, the group tells.
 *
 * The application that has the display may rent rectangles of its view to other applications (screen rent, see libdmview.h):
 * their views are drawn over its own, each into its rectangle, and they get the touches that began in it and the keys when they have
 * the focus. The service only composes - the owner's view first, the rented ones over it, into the same framebuffer - so turning
 * and presenting work on the whole frame as before.
 *
 * The keyboard of symbols: a keyboard has not every character, and nobody learns where the rest is - they are on the screen, to touch. The MIC key
 * (without sym: with it it is a zero) opens a view of the service, symbols.dmv ($DMVIEW_SYMBOLS, else /eviews/dmview/symbols.dmv), over the lower
 * part of the display; a touch in it is the view's, not the application's, and the view says what was chosen (EMIT char, the character; EMIT
 * close) - the character goes to the application as the key of a keyboard would. The view stays until it is closed (a password has many).
 * Esc or the MIC key close it too.
 *
 * A view designed for a portrait screen on a landscape display (or the
 * other way round) is turned by 90 degrees: it is drawn into a buffer of
 * its own orientation, and what changed is copied turned onto the screen;
 * touches are turned back. $DMVIEW_ROTATION (0, 90, 180, 270 - clockwise)
 * turns every view by that angle instead.
 */

#define CLAIM_POLL_MS   100u     /* Longest wait - claims and stop requests are seen this fast */
#define MAX_BATCH       64u      /* Events taken between two drawings */
#define BAND_ROWS       20u      /* Rows of a turned view drawn at once (in internal RAM) */
#define ROTATE_TILE     16u      /* Lines of a view turned at once - they stay in the cache */
#define KEY_ESC         0x29u    /* USB HID usage */
#define KEY_MIC         0x101u   /* dmdrvi: the key with a microphone (no USB code); with sym it is a zero, the layout says so */
#define SYMBOLS_DEFAULT "/eviews/dmview/symbols.dmv"

typedef struct
{
    const char*         name;
    const char*         path;       /* The display's node */
    void*               gfx;
    dmdrvi_gfx_info_t   info;
    libdmview_surface_t screen;     /* The display's framebuffer */
    libdmview_surface_t surface;    /* What the view draws into: the screen, or `turned` */
    uint16_t            rotation;   /* Clockwise degrees the view is turned by on the screen */
    void*               turned;     /* Buffer of a turned view */
    libdmview_rect_t    last;       /* Turned and double buffered: what the previous frame changed */
    void*               band;       /* Internal RAM a band of a turned view is drawn in */
    bool                banded;     /* Turned views are drawn in bands, straight onto the screen */
    bool                swap;       /* ... presented by swapping the buffers, without a copy */
    libinput_reader_t   reader;     /* NULL: no input (libinput is not there) */
    char                group[DMDRVI_DEVFS_GROUP_NAME_MAX];  /* The friends_group of the display: the events of its inputs say the same */
    libdmview_display_t display;
    uint32_t            generation;
    libdmview_t         view;
    libdmview_rents_t   rents;      /* The views of the applications in the rents of the claim that is shown */
    char*               view_path;
    dmosi_semaphore_t   wakeup;
    bool                present;    /* The driver has DMDRVI_IOCTL_GFX_PRESENT */
    libdmview_t         symbols;    /* The keyboard of symbols, NULL: closed */
    libdmview_rect_t    symbols_rect;   /* ... where it is on the display */
    libdmview_surface_t symbols_surface;
    bool                symbols_touch;  /* A touch that began in it is going on */
    bool                symbols_failed; /* No such view: said once */
} service_t;

static char* concat(const char* a, const char* b, const char* c)
{
    size_t la = strlen(a), lb = strlen(b), lc = strlen(c);
    char* s = Dmod_Malloc(la + lb + lc + 1U);
    if (s != NULL)
    {
        memcpy(s, a, la);
        memcpy(s + la, b, lb);
        memcpy(s + la + lb, c, lc + 1U);
    }
    return s;
}

/* ---- Devices ---- */

/*
 * Make `area` (NULL: everything) of what was drawn visible. With
 * DMDRVI_IOCTL_GFX_PRESENT a double buffered display shows the finished
 * frame at the next vertical blank - nothing is ever drawn on the screen -
 * and the drawing buffer changes: the surface follows it. A driver without
 * it gets the drawing flushed, as before.
 */
static bool present(service_t* s, const dmdrvi_gfx_rect_t* area)
{
    if (s->present)
    {
        int ret = Dmod_Ioctl(s->gfx, DMDRVI_IOCTL_GFX_PRESENT, (void*)area);
        if (ret == 0)
        {
            void* pixels = NULL;
            if (s->info.buffer_count > 1 && Dmod_Ioctl(s->gfx, DMDRVI_IOCTL_GFX_GET_FRAMEBUFFER, &pixels) == 0 &&
                pixels != NULL)
            {
                s->screen.pixels = pixels;
                if (s->turned == NULL)
                    s->surface.pixels = pixels;
            }
            return true;
        }
        if (ret != -ENOTTY)
        {
            DMOD_LOG_WARN("dmview: presenting on %s failed (%d)\n", s->name, ret);
            return false;
        }
        s->present = false;
    }
    return dmvfs_fflush(s->gfx) == 0;         /* The driver makes the drawing visible (data cache) */
}

static bool open_display(service_t* s, const char* path)
{
    void* pixels = NULL;
    s->gfx = Dmod_FileOpen(path, "r+");
    if (s->gfx == NULL)
    {
        DMOD_LOG_ERROR("dmview: cannot open display %s\n", path);
        return false;
    }
    if (Dmod_Ioctl(s->gfx, DMDRVI_IOCTL_GFX_GET_INFO, &s->info) != 0 ||
        Dmod_Ioctl(s->gfx, DMDRVI_IOCTL_GFX_GET_FRAMEBUFFER, &pixels) != 0 || pixels == NULL)
    {
        DMOD_LOG_ERROR("dmview: %s is not a usable display\n", path);
        return false;
    }
    s->screen.pixels = pixels;
    s->screen.width = s->info.width;
    s->screen.height = s->info.height;
    s->screen.stride = s->info.stride;
    s->screen.format = (uint8_t)s->info.pixel_format;
    s->surface = s->screen;
    s->present = true;
    if (s->info.buffer_count > 1)
        DMOD_LOG_INFO("dmview: %s is double buffered\n", path);
    return true;
}

/* ---- Rotation ---- */

static uint32_t bytes_per_pixel(uint8_t format)
{
    return (format == DMDRVI_GFX_PIXEL_FORMAT_RGB565) ? 2U : 4U;      /* What libdmview draws */
}

/* The angle to turn a view of w x h by: $DMVIEW_ROTATION, else 90 when it
 * fits the screen only turned */
static uint16_t rotation_for(const service_t* s, uint16_t w, uint16_t h)
{
    const char* env = Dmod_GetEnv("DMVIEW_ROTATION");
    if (env != NULL && env[0] != '\0')
    {
        uint32_t angle = 0;
        for (const char* p = env; *p >= '0' && *p <= '9'; p++)
            angle = angle * 10U + (uint32_t)(*p - '0');
        if (angle == 0 || angle == 90 || angle == 180 || angle == 270)
            return (uint16_t)angle;
        DMOD_LOG_WARN("dmview: DMVIEW_ROTATION=%s is not 0, 90, 180 or 270 - ignored\n", env);
    }
    bool fits = w <= s->screen.width && h <= s->screen.height;
    bool fits_turned = w <= s->screen.height && h <= s->screen.width;
    return (!fits && fits_turned) ? 90U : 0U;
}

/* Draw views turned by `rotation`: into a buffer of the turned size */
static void set_rotation(service_t* s, uint16_t rotation)
{
    if (rotation == s->rotation && (rotation == 0) == (s->turned == NULL))
        return;
    if (s->turned != NULL)
        Dmod_Free(s->turned);
    s->turned = NULL;
    s->rotation = 0;
    s->surface = s->screen;
    if (rotation == 0)
        return;

    libdmview_surface_t turned = s->screen;
    if (rotation != 180)
    {
        turned.width = s->screen.height;
        turned.height = s->screen.width;
    }
    turned.stride = turned.width * bytes_per_pixel(turned.format);
    turned.pixels = Dmod_Malloc((size_t)turned.stride * turned.height);
    if (turned.pixels == NULL)
    {
        DMOD_LOG_ERROR("dmview: no memory to turn views on %s\n", s->name);
        return;
    }
    s->turned = turned.pixels;
    s->surface = turned;
    s->last = (libdmview_rect_t){ 0, 0, turned.width, turned.height };    /* The other buffer holds nothing of it */
    s->swap = s->info.buffer_count > 1;
    s->banded = false;
    if (s->band != NULL)
        Dmod_Free(s->band);
    s->band = NULL;
    if (s->swap)
    {
        /* A band in the internal RAM (the DMA reaches it): what is drawn there is turned onto the screen at once */
        s->band = Dmod_MallocTagged("dma,fast,main", (size_t)BAND_ROWS * turned.stride);
        s->banded = s->band != NULL;
    }
    s->rotation = rotation;
    DMOD_LOG_INFO("dmview: views on %s are turned by %u degrees\n", s->name, (unsigned)rotation);
}

/* Copy `r` of the turned buffer onto the screen; returns the screen's area */
static dmdrvi_gfx_rect_t copy_rect(service_t* s, const libdmview_surface_t* from_surface, const libdmview_rect_t* r)
{
    const uint32_t bpp = bytes_per_pixel(s->screen.format);
    const int32_t sw = s->screen.width, sh = s->screen.height, stride = (int32_t)s->screen.stride;
    uint8_t* base = s->screen.pixels;
    uint8_t* origin;                    /* The view's (0, 0) on the screen */
    int32_t step_x, step_y;             /* Bytes on the screen from one view pixel to the next, the next line */
    dmdrvi_gfx_rect_t area;
    switch (s->rotation)
    {
        case 90:
            origin = base + (sw - 1) * (int32_t)bpp;
            step_x = stride;
            step_y = -(int32_t)bpp;
            area = (dmdrvi_gfx_rect_t){ (uint16_t)(sw - (r->y + r->h)), (uint16_t)r->x, r->h, r->w };
            break;
        case 180:
            origin = base + (sh - 1) * stride + (sw - 1) * (int32_t)bpp;
            step_x = -(int32_t)bpp;
            step_y = -stride;
            area = (dmdrvi_gfx_rect_t){ (uint16_t)(sw - (r->x + r->w)), (uint16_t)(sh - (r->y + r->h)), r->w, r->h };
            break;
        default:    /* 270 */
            origin = base + (sh - 1) * stride;
            step_x = -stride;
            step_y = (int32_t)bpp;
            area = (dmdrvi_gfx_rect_t){ (uint16_t)r->y, (uint16_t)(sh - (r->x + r->w)), r->h, r->w };
            break;
    }

    /* A few lines at a time, column by column: the screen is written in runs */
    const uint8_t* src = from_surface->pixels;
    for (int32_t y0 = r->y; y0 < r->y + r->h; y0 += (int32_t)ROTATE_TILE)
    {
        int32_t y1 = y0 + (int32_t)ROTATE_TILE;
        if (y1 > r->y + r->h)
            y1 = r->y + r->h;
        for (int32_t x = r->x; x < r->x + r->w; x++)
        {
            const uint8_t* from = src + (size_t)y0 * from_surface->stride + (size_t)x * bpp;
            uint8_t* to = origin + x * step_x + y0 * step_y;
            if (bpp == 2U)
            {
                const int32_t ss = (int32_t)from_surface->stride;
                int32_t y = y0;
                /* Two pixels of a column are one word on the screen (neighbours there), once the address is aligned */
                const uint8_t* lowest = (step_y > 0) ? to : to - 2;
                if (((uintptr_t)lowest & 3U) != 0U && y < y1)
                {
                    *(uint16_t*)to = *(const uint16_t*)from;
                    y++, from += ss, to += step_y;
                }
                for (; y + 1 < y1; y += 2, from += 2 * ss, to += 2 * step_y)
                {
                    uint32_t a = *(const uint16_t*)from, b = *(const uint16_t*)(from + ss);
                    if (step_y > 0)
                        *(uint32_t*)to = a | (b << 16);
                    else
                        *(uint32_t*)(to - 2) = b | (a << 16);
                }
                if (y < y1)
                    *(uint16_t*)to = *(const uint16_t*)from;
            }
            else
            {
                for (int32_t y = y0; y < y1; y++, from += from_surface->stride, to += step_y)
                    *(uint32_t*)to = *(const uint32_t*)from;
            }
        }
    }
    return area;
}

static dmdrvi_gfx_rect_t copy_turned(service_t* s, const libdmview_rect_t* r)
{
    return copy_rect(s, &s->surface, r);
}

static libdmview_rect_t rect_union(const libdmview_rect_t* a, const libdmview_rect_t* b)
{
    if (a->w == 0 || a->h == 0)
        return *b;
    if (b->w == 0 || b->h == 0)
        return *a;
    int32_t x0 = (a->x < b->x) ? a->x : b->x, y0 = (a->y < b->y) ? a->y : b->y;
    int32_t x1 = (a->x + a->w > b->x + b->w) ? a->x + a->w : b->x + b->w;
    int32_t y1 = (a->y + a->h > b->y + b->h) ? a->y + a->h : b->y + b->h;
    return (libdmview_rect_t){ (int16_t)x0, (int16_t)y0, (uint16_t)(x1 - x0), (uint16_t)(y1 - y0) };
}

/*
 * A turned view on a double buffered display: the turned buffer always
 * holds the whole frame, so the drawing buffer - two frames behind - is
 * brought up to date from it where this frame and the previous one changed,
 * and the buffers are swapped: the driver has nothing to copy (PRESENT copies
 * what changed into the other buffer). Back to PRESENT if the driver cannot.
 */
static bool swap_turned(service_t* s, const libdmview_rect_t* changed)
{
    libdmview_rect_t both = rect_union(changed, &s->last);
    dmdrvi_gfx_rect_t area = copy_turned(s, &both);
    void* pixels = NULL;
    if (Dmod_Ioctl(s->gfx, DMDRVI_IOCTL_GFX_SWAP_BUFFERS, NULL) == 0 &&
        Dmod_Ioctl(s->gfx, DMDRVI_IOCTL_GFX_GET_FRAMEBUFFER, &pixels) == 0 && pixels != NULL)
    {
        s->screen.pixels = pixels;
        s->last = *changed;
        return true;
    }
    s->swap = false;
    return present(s, &area);
}

/* A band of a banded render, turned onto the screen's drawing buffer */
static void turn_band(void* user, const libdmview_surface_t* band, const libdmview_rect_t* area)
{
    (void)copy_rect((service_t*)user, band, area);
}

/* Banded: the drawing buffer holds the frame already - swap. False when the driver cannot (banding stops) */
static bool swap_banded(service_t* s, const libdmview_rect_t* changed)
{
    void* pixels = NULL;
    if (Dmod_Ioctl(s->gfx, DMDRVI_IOCTL_GFX_SWAP_BUFFERS, NULL) == 0 &&
        Dmod_Ioctl(s->gfx, DMDRVI_IOCTL_GFX_GET_FRAMEBUFFER, &pixels) == 0 && pixels != NULL)
    {
        s->screen.pixels = pixels;
        s->last = *changed;
        return true;
    }
    s->banded = false;
    s->swap = false;
    libdmview_invalidate(s->view);
    return false;
}

/* A touch on the screen, in the turned view's coordinates */
static void turn_input(const service_t* s, dmdrvi_input_state_t* state)
{
    const int32_t sw = s->screen.width, sh = s->screen.height;
    for (uint32_t i = 0; i < state->contact_count && i < DMDRVI_INPUT_MAX_CONTACTS; i++)
    {
        int32_t x = state->contacts[i].x, y = state->contacts[i].y;
        switch (s->rotation)
        {
            case 90:  state->contacts[i].x = (uint16_t)y;            state->contacts[i].y = (uint16_t)(sw - 1 - x); break;
            case 180: state->contacts[i].x = (uint16_t)(sw - 1 - x); state->contacts[i].y = (uint16_t)(sh - 1 - y); break;
            default:  state->contacts[i].x = (uint16_t)(sh - 1 - y); state->contacts[i].y = (uint16_t)x;            break;
        }
    }
    int16_t dx = state->dx, dy = state->dy;
    switch (s->rotation)
    {
        case 90:  state->dx = dy;                 state->dy = (int16_t)-dx; break;
        case 180: state->dx = (int16_t)-dx;       state->dy = (int16_t)-dy; break;
        default:  state->dx = (int16_t)-dy;       state->dy = dx;           break;
    }
}

/* ---- Views ---- */

/* Path of the view to show now, allocated; NULL when there is none */
static char* choose_view(service_t* s)
{
    size_t length = 0;
    uint32_t generation = 0;
    if (libdmview_display_view(s->display, &generation, NULL, 0, &length) == -ERANGE)
    {
        char* path = Dmod_Malloc(length + 1U);
        if (path != NULL && libdmview_display_view(s->display, &generation, path, length + 1U, &length) == 0)
        {
            s->generation = generation;
            return path;
        }
        if (path != NULL)
            Dmod_Free(path);
    }
    s->generation = generation;

    const char* dir = Dmod_GetEnv("DMVIEW_VIEWS");
    if (dir != NULL && dir[0] != '\0')
    {
        char* path = concat(dir, (dir[strlen(dir) - 1] == '/') ? "" : "/", s->name);
        char* file = (path != NULL) ? concat(path, ".dmv", "") : NULL;
        if (path != NULL)
            Dmod_Free(path);
        if (file != NULL && Dmod_FileAvailable(file))
            return file;
        if (file != NULL)
            Dmod_Free(file);
    }
    const char* fallback = Dmod_GetEnv("DMVIEW_DEFAULT");
    return (fallback != NULL && fallback[0] != '\0') ? Dmod_StrDup(fallback) : NULL;
}

static void show_view(service_t* s, char* path)
{
    if (path != NULL && s->view_path != NULL && strcmp(path, s->view_path) == 0 && s->view != NULL)
    {
        Dmod_Free(path);
        return;
    }
    bool was_shown = s->view != NULL;
    if (s->symbols != NULL)
    {
        libdmview_close(s->symbols);            /* (what it covered is the next view's: it is drawn whole) */
        s->symbols = NULL;
        s->symbols_touch = false;
    }
    libdmview_close(s->view);
    s->view = NULL;
    if (s->view_path != NULL)
        Dmod_Free(s->view_path);
    s->view_path = path;
    if (path == NULL)
    {
        DMOD_LOG_WARN("dmview: no view for %s (DMVIEW_VIEWS, DMVIEW_DEFAULT)\n", s->name);
        if (!was_shown)
            return;                     /* What the display shows - a splash screen - stays */
        dmdrvi_gfx_fill_rect_t all = { 0, 0, s->info.width, s->info.height, 0xFF000000u };
        (void)Dmod_Ioctl(s->gfx, DMDRVI_IOCTL_GFX_FILL_RECT, &all);
        present(s, NULL);
        return;
    }
    int status = 0;
    s->view = libdmview_open(path, &status);
    if (s->view == NULL)
    {
        DMOD_LOG_ERROR("dmview: cannot show %s on %s (%d)\n", path, s->name, status);
    }
    else
    {
        uint16_t w = 0, h = 0;
        (void)libdmview_get_size(s->view, &w, &h);
        set_rotation(s, rotation_for(s, w, h));
        (void)libdmview_attach(s->view, s->display);   /* The channel of the claim it is shown for */
        DMOD_LOG_INFO("dmview: showing %s on %s\n", path, s->name);
    }
}

/* ---- The keyboard of symbols ---- */

static bool in_rect(const libdmview_rect_t* r, int32_t x, int32_t y)
{
    return x >= r->x && y >= r->y && x < (int32_t)r->x + r->w && y < (int32_t)r->y + r->h;
}

/* What the owner (or a rent) drew over the keyboard is the keyboard's again; what the keyboard covered is theirs */
static void symbols_close(service_t* s)
{
    if (s->symbols == NULL)
        return;
    libdmview_close(s->symbols);
    s->symbols = NULL;
    s->symbols_touch = false;
    if (s->view != NULL)
        libdmview_invalidate_rect(s->view, &s->symbols_rect);
}

static void symbols_open(service_t* s)
{
    if (s->symbols != NULL || s->view == NULL || s->turned != NULL)
        return;                         /* (a turned view: the keyboard is not drawn turned) */
    const char* path = Dmod_GetEnv("DMVIEW_SYMBOLS");
    if (path == NULL || path[0] == '\0')
        path = SYMBOLS_DEFAULT;
    int status = 0;
    libdmview_t view = Dmod_FileAvailable(path) ? libdmview_open(path, &status) : NULL;
    if (view == NULL)
    {
        if (!s->symbols_failed)
            DMOD_LOG_WARN("dmview: no keyboard of symbols (%s: %d)\n", path, status);
        s->symbols_failed = true;
        return;
    }
    uint16_t w = 0, h = 0;
    (void)libdmview_get_size(view, &w, &h);
    if (w == 0 || h == 0 || w > s->screen.width || h > s->screen.height)
    {
        DMOD_LOG_WARN("dmview: the keyboard of symbols is %ux%u, the display %ux%u\n", w, h, s->screen.width, s->screen.height);
        libdmview_close(view);
        return;
    }
    s->symbols = view;
    s->symbols_rect.x = (int16_t)((s->screen.width - w) / 2U);          /* (at the bottom, in the middle) */
    s->symbols_rect.y = (int16_t)(s->screen.height - h);
    s->symbols_rect.w = w;
    s->symbols_rect.h = h;
    s->symbols_touch = false;
    libdmview_invalidate(view);
}

/* The surface of the keyboard: the part of the one of the view that it covers */
static void symbols_surface(service_t* s)
{
    const uint32_t bpp = (s->surface.format == DMDRVI_GFX_PIXEL_FORMAT_RGB565) ? 2U : 4U;
    s->symbols_surface = s->surface;
    s->symbols_surface.pixels = (uint8_t*)s->surface.pixels + (size_t)s->symbols_rect.y * s->surface.stride + (size_t)s->symbols_rect.x * bpp;
    s->symbols_surface.width = s->symbols_rect.w;
    s->symbols_surface.height = s->symbols_rect.h;
}

/* A character the keyboard gave: for the application as the key of a keyboard would be (no key: the code is 0) */
static void symbols_char(service_t* s, uint32_t codepoint)
{
    for (int down = 1; down >= 0; down--)
    {
        if (!libdmview_rents_key(s->rents, 0, codepoint, down != 0, 0) && s->view != NULL)
            (void)libdmview_key(s->view, 0, codepoint, down != 0, 0);
    }
}

/* What the view of the keyboard said: a character, or that it is done */
static void symbols_events(service_t* s)
{
    libdmview_event_t event;
    while (s->symbols != NULL && libdmview_take_event(s->symbols, &event) == 0)
    {
        if (strcmp(event.name, "char") == 0 && event.value > 0)
            symbols_char(s, (uint32_t)event.value);
        else if (strcmp(event.name, "close") == 0)
            symbols_close(s);
    }
}

/* A state of the touch panel: true when it is the keyboard's (a touch that began on it, to its end) */
static bool symbols_input(service_t* s, const dmdrvi_input_state_t* state, uint32_t now)
{
    if (s->symbols == NULL)
        return false;
    const bool touching = state->contact_count > 0;
    if (!s->symbols_touch)
    {
        if (!touching || !in_rect(&s->symbols_rect, state->contacts[0].x, state->contacts[0].y) ||
            state->contacts[0].event != DMDRVI_INPUT_CONTACT_DOWN)
            return false;
        s->symbols_touch = true;
    }
    dmdrvi_input_state_t local = *state;
    for (uint32_t i = 0; i < local.contact_count && i < DMDRVI_INPUT_MAX_CONTACTS; i++)
    {
        int32_t x = (int32_t)local.contacts[i].x - s->symbols_rect.x, y = (int32_t)local.contacts[i].y - s->symbols_rect.y;
        local.contacts[i].x = (uint16_t)(x < 0 ? 0 : (x >= s->symbols_rect.w ? s->symbols_rect.w - 1 : x));
        local.contacts[i].y = (uint16_t)(y < 0 ? 0 : (y >= s->symbols_rect.h ? s->symbols_rect.h - 1 : y));
    }
    (void)libdmview_input(s->symbols, &local, now);
    if (!touching)
        s->symbols_touch = false;
    symbols_events(s);
    return true;
}

/* The MIC key opens the keyboard (and closes it), Esc closes it: true when the key was taken */
static bool symbols_key(service_t* s, const libinput_event_t* event)
{
    if (event->u.key.action != LIBINPUT_ACTION_DOWN)
        return false;
    if (event->u.key.code == KEY_MIC && event->u.key.codepoint == 0)
    {
        if (s->symbols != NULL)
            symbols_close(s);
        else
            symbols_open(s);
        return true;
    }
    if (event->u.key.code == KEY_ESC && s->symbols != NULL)
    {
        symbols_close(s);
        return true;
    }
    return false;
}

/* Over what was drawn this frame: the keyboard, again where something drew over it */
static void symbols_render(service_t* s, libdmview_rect_t* changed, bool* drawn)
{
    if (s->symbols == NULL)
        return;
    libdmview_rect_t over = { s->symbols_rect.x, s->symbols_rect.y, s->symbols_rect.w, s->symbols_rect.h };
    if (*drawn && !(changed->x >= over.x + (int32_t)over.w || changed->y >= over.y + (int32_t)over.h ||
                    over.x >= changed->x + (int32_t)changed->w || over.y >= changed->y + (int32_t)changed->h))
        libdmview_invalidate(s->symbols);
    symbols_surface(s);
    libdmview_rect_t mine;
    if (libdmview_render(s->symbols, &s->symbols_surface, &mine) > 0)
    {
        mine.x = (int16_t)(mine.x + s->symbols_rect.x);
        mine.y = (int16_t)(mine.y + s->symbols_rect.y);
        *changed = *drawn ? rect_union(changed, &mine) : mine;
        *drawn = true;
    }
}

/* An event of libinput: a state (touch, buttons) is the view's, a key is the application's */
static void handle_event(service_t* s, const libinput_event_t* event, uint32_t now)
{
    if (s->view == NULL || strcmp(event->group, s->group) != 0)
        return;                     /* The input of another display */
    if (event->type == LIBINPUT_EVENT_STATE)
    {
        dmdrvi_input_state_t state = event->u.state;
        if (s->turned != NULL)
            turn_input(s, &state);
        if (symbols_input(s, &state, now))
            return;                 /* the keyboard of symbols has this touch */
        (void)libdmview_rents_input(s->rents, &state, now);     /* (what is a rent's is taken out: the rest is the owner's) */
        (void)libdmview_input(s->view, &state, now);
    }
    else if (event->type == LIBINPUT_EVENT_KEY)
    {
        const bool down = event->u.key.action == LIBINPUT_ACTION_DOWN;
        if (symbols_key(s, event))
            return;                 /* MIC, Esc: the keyboard of symbols */
        if (libdmview_rents_key(s->rents, event->u.key.code, event->u.key.codepoint, down, event->u.key.modifiers))
            return;                 /* The application in the rent that has the focus has it */
        (void)libdmview_key(s->view, event->u.key.code, event->u.key.codepoint, down, event->u.key.modifiers);
    }
}

/* ---- Main loop ---- */

#if DMVIEW_DMA
/*
 * Long runs of image lines (a wallpaper into a band) by the DMA, memory -> memory: the CPU reads the external RAM a line of
 * the cache at a time and waits for each, the DMA streams it. A stream is leased for a copy only (the drivers need theirs);
 * what the DMA cannot do (no free stream, no memory -> memory, the alignment of the external RAM) is left to memcpy.
 */
#define DMA_CONTROLLER      0u
#define DMA_STREAMS         8u
#define DMA_ALIGN           64u          /* The longest line of a data cache: the DMA reads the external RAM in lines */
#define DMA_MAX             0x40000u
#define DMA_WAIT_MS         20u

static bool dma_copy(void* user, void* dst, const void* src, size_t n, const void* src_end)
{
    (void)user;
    (void)src_end;
    if ((((uintptr_t)src | n) & (DMA_ALIGN - 1U)) != 0U || n > DMA_MAX)
        return false;
    dmdma_lease_t lease = NULL;
    for (uint32_t st = 0; st < DMA_STREAMS && lease == NULL; st++)
        lease = dmdma_lease_acquire(DMA_CONTROLLER, (dmdma_stream_t)st);
    if (lease == NULL)
        return false;
    dmdma_transfer_config_t t = {
        .direction = dmdma_direction_memory_to_memory, .request = 0, .source_address = src, .destination_address = dst,
        .source_width = dmdma_data_width_byte, .destination_width = dmdma_data_width_byte, .source_increment = true,
        .destination_increment = true, .circular = false, .priority = dmdma_priority_high, .element_count = n, .timeout_ms = 0,
    };
    bool busy = dmdma_lease_start(lease, &t) == 0;
    bool started = busy;
    uint32_t t0 = dmosi_get_tick_count();
    while (busy && dmosi_get_tick_count() - t0 < DMA_WAIT_MS)
        busy = dmdma_lease_is_busy(lease);
    if (busy)
        dmdma_lease_abort(lease);
    dmdma_lease_release(lease);
    return started && !busy;
}
#endif

static void run(service_t* s)
{
#if DMVIEW_DMA
    libdmview_set_copier(dma_copy, NULL);
#endif
    uint32_t deadline = 0;              /* Ms until what the view has due, from `deadline_from` */
    uint32_t deadline_from = dmosi_get_tick_count();
    while (!libsystemd_stop_requested())
    {
        /* What is left of it - drawing took some: a late frame waits for nothing */
        uint32_t spent = dmosi_get_tick_count() - deadline_from;
        uint32_t left = (deadline == LIBDMVIEW_NO_DEADLINE) ? deadline : (spent < deadline) ? deadline - spent : 0U;
        uint32_t wait = (left < CLAIM_POLL_MS) ? left : CLAIM_POLL_MS;

        /* One wait for every input there is: an event, or what is left until the view has something due */
        libinput_event_t event;
        int got = 0;
        if (s->reader != NULL)
            got = libinput_read(s->reader, &event, wait);
        else
            (void)dmosi_semaphore_wait(s->wakeup, 1, (int32_t)wait);

        if (got < 0)
            (void)dmosi_semaphore_wait(s->wakeup, 1, (int32_t)wait);      /* (not a busy loop) */

        uint32_t now = dmosi_get_tick_count();
        for (uint32_t n = 0; got == 1 && n < MAX_BATCH; n++)
        {
            handle_event(s, &event, now);
            got = libinput_read(s->reader, &event, 0);
        }
        deadline = (s->view != NULL) ? libdmview_update(s->view, now) : LIBDMVIEW_NO_DEADLINE;
        uint32_t rented_deadline = libdmview_rents_update(s->rents, now);
        if (rented_deadline < deadline)
            deadline = rented_deadline;
        if (s->symbols != NULL)
        {
            uint32_t symbols_deadline = libdmview_update(s->symbols, now);
            if (symbols_deadline < deadline)
                deadline = symbols_deadline;
            symbols_events(s);
        }
        deadline_from = now;

        /* A view going to another view, or a claim that came or went */
        const char* next = (s->view != NULL) ? libdmview_take_goto(s->view) : NULL;
        if (next != NULL)
            show_view(s, Dmod_StrDup(next));
        if (libdmview_display_generation(s->display) != s->generation)
        {
            if (s->reader != NULL)
                (void)libinput_reader_flush(s->reader);            /* what was typed for the view that went is not for the next one */
            show_view(s, choose_view(s));
            if (s->view != NULL)
                (void)libdmview_attach(s->view, s->display);   /* (the same view, another claim) */
        }

        /* Rents that came, changed or went: where one was and is not, the owner draws again */
        libdmview_rect_t vacated;
        if (libdmview_rents_sync(s->rents, &vacated) && s->view != NULL && vacated.w != 0)
            libdmview_invalidate_rect(s->view, &vacated);

        /* The owner's view, then the rented ones over it (what the owner drew over a rent is the rent's again) */
        libdmview_rect_t changed = { 0, 0, 0, 0 };
        bool drawn;
        libdmview_rents_prepare(s->rents, s->view, &s->surface);
        const bool banded = s->banded && s->view != NULL;
        if (banded)
            drawn = libdmview_render_banded(s->view, &s->surface, s->band, BAND_ROWS, turn_band, s, &s->last, &changed) > 0;
        else
            drawn = s->view != NULL && libdmview_render(s->view, &s->surface, &changed) > 0;
        libdmview_rect_t rented;
        if (drawn)
            libdmview_rents_damage(s->rents, &changed);
        if (libdmview_rents_render(s->rents, &s->surface, &rented) > 0)
        {
            if (s->banded)
            {
                /* A rent draws over the whole frame, which only the turned buffer holds: not banded */
                s->banded = false;
                libdmview_invalidate(s->view);
                continue;
            }
            changed = drawn ? rect_union(&changed, &rented) : rented;
            drawn = true;
        }
        symbols_render(s, &changed, &drawn);
        if (drawn)
        {
            dmdrvi_gfx_rect_t area = { (uint16_t)changed.x, (uint16_t)changed.y, changed.w, changed.h };
            if (banded && s->banded)
            {
                (void)swap_banded(s, &changed);
                continue;
            }
            if (s->turned != NULL && s->swap)
            {
                if (swap_turned(s, &changed))
                    libdmview_rents_presented(s->rents);
                else if (s->view != NULL)
                    libdmview_invalidate(s->view);
                continue;
            }
            if (s->turned != NULL)
                area = copy_turned(s, &changed);
            if (present(s, &area))
                libdmview_rents_presented(s->rents);
            else if (s->view != NULL)
                libdmview_invalidate(s->view);
        }
    }
}

int main(int argc, char* argv[])
{
    service_t s;
    memset(&s, 0, sizeof(s));

    if (argc < 2 || argv[1][0] == '\0')
    {
        Dmod_Printf("Usage: dmview <display name> [<display node>]\n");
        Dmod_Printf("Started per display from dmview@.ini - see dmview.rules\n");
        return -EINVAL;
    }
    s.name = argv[1];
    char* default_path = concat("/dev/", s.name, "");
    s.path = (argc > 2 && argv[2][0] != '\0') ? argv[2] : default_path;

    int ret = 0;
    s.wakeup = dmosi_semaphore_create(0, 1);
    if (s.wakeup == NULL || default_path == NULL || !open_display(&s, s.path))
        ret = -ENODEV;
    if (ret == 0)
    {
        dmdrvi_devfs_group_t group;
        if (Dmod_Ioctl(s.gfx, DMDRVI_IOCTL_DEVFS_GET_GROUP, &group) == 0)
            memcpy(s.group, group.name, sizeof(s.group));
        DMOD_LOG_INFO("dmview: %s takes the input of the group \"%s\"\n", s.path, s.group);
        s.reader = libinput_reader_open();
        if (s.reader == NULL)
            DMOD_LOG_WARN("dmview: %s has no input (libinput has no reader for it)\n", s.name);
        s.display = libdmview_display_register(s.name);
        if (s.display == NULL)
        {
            DMOD_LOG_ERROR("dmview: display %s is already served\n", s.name);
            ret = -EBUSY;
        }
        else
        {
            s.rents = libdmview_rents_create(s.display);
            if (s.rents == NULL)
                ret = -ENOMEM;
        }
    }
    if (ret == 0)
    {
        libsystemd_set_stop_semaphore(s.wakeup);
        show_view(&s, choose_view(&s));
        run(&s);
        libsystemd_set_stop_semaphore(NULL);
    }

    libdmview_rents_destroy(s.rents);
    libdmview_close(s.symbols);
    libdmview_close(s.view);
    if (s.turned != NULL)
        Dmod_Free(s.turned);
    if (s.band != NULL)
        Dmod_Free(s.band);
    if (s.view_path != NULL)
        Dmod_Free(s.view_path);
    libdmview_display_unregister(s.display);
    if (s.reader != NULL)
        libinput_reader_close(s.reader);
    if (s.gfx != NULL)
        Dmod_FileClose(s.gfx);
    if (s.wakeup != NULL)
        dmosi_semaphore_destroy(s.wakeup);
    if (default_path != NULL)
        Dmod_Free(default_path);
    return ret;
}
