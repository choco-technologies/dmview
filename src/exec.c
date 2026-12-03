#include "private.h"
#include "layout.h"
#include "dmhaman.h"
#include <errno.h>
#include <string.h>

/*
 * The interpreter. One switch over the opcodes; every operand is read at a
 * constant offset (OPOFF()). The view was validated when it was loaded, so no
 * index or offset is checked here.
 *
 * While drawing, every variable read is recorded for the innermost box (its
 * dependency row): a later change of the variable redraws exactly the boxes
 * that read it.
 */

#define VARBIT(insn, i)     (((insn)[2] & (1u << (i))) != 0)
#define FORMAT_MAX_WIDTH    16u          /* Widest padding of a FORMAT conversion */

/* ---- Variables ---- */

static inline int32_t context_box(const struct libdmview* v)
{
    return v->drawing ? v->frames[v->depth].box : v->handler_box;
}

static inline void record(struct libdmview* v, uint32_t word, uint32_t bit)
{
    if (!v->drawing)
        return;
    int32_t box = v->frames[v->depth].box;
    uint32_t row = (box == ROOT) ? v->box_count : (uint32_t)box;
    uint32_t* deps = &v->deps[row * v->dep_words + word];
    if ((*deps & bit) == 0)
    {
        *deps |= bit;
        v->dep_counts[word * 32U + (uint32_t)__builtin_ctz(bit)]++;
    }
}

/* A row's bits gone: they are not counted any more */
static void clear_deps(struct libdmview* v, uint32_t row)
{
    uint32_t* deps = v->deps + row * v->dep_words;
    for (uint32_t w = 0; w < v->dep_words; w++)
    {
        for (uint32_t bits = deps[w]; bits != 0; bits &= bits - 1U)
            v->dep_counts[w * 32U + (uint32_t)__builtin_ctz(bits)]--;
        deps[w] = 0;
    }
}

static inline void record_builtin(struct libdmview* v, uint32_t bit)
{
    record(v, v->dep_words - 1U, bit);
}

static int32_t builtin_value(struct libdmview* v, uint32_t index)
{
    int32_t box = context_box(v);
    const rbox_t* b = (box != ROOT) ? &v->boxes[box] : NULL;

    switch (index)
    {
        case DMV_VAR_BOX_W:
            return (b != NULL) ? b->bounds.x1 - b->bounds.x0 : (int32_t)v->surface_w;
        case DMV_VAR_BOX_H:
            return (b != NULL) ? b->bounds.y1 - b->bounds.y0 : (int32_t)v->surface_h;
        case DMV_VAR_BOX_PRESSED:
            record_builtin(v, DEP_PRESSED);
            return (box != ROOT && box == v->captured && v->down) ? 1 : 0;
        case DMV_VAR_BOX_CONTACTS:
            record_builtin(v, DEP_CONTACTS);
            return (box != ROOT && box == v->captured && v->down) ? (v->pinch_active ? 2 : 1) : 0;
        case DMV_VAR_BOX_SX:
            record_builtin(v, DEP_SCROLL);
            return (b != NULL) ? b->sx : 0;
        case DMV_VAR_BOX_SY:
            record_builtin(v, DEP_SCROLL);
            return (b != NULL) ? b->sy : 0;
        case DMV_VAR_BOX_FOCUSED:
            record_builtin(v, DEP_FOCUSED);
            return 0;
        case DMV_VAR_VIEW_W:
            return v->surface_w;
        case DMV_VAR_VIEW_H:
            return v->surface_h;
        case DMV_VAR_TIME:
            return (int32_t)(v->now_ms - v->start_ms);
        default:
            return (index >= DMV_VAR_EV_CONTACT && index <= DMV_VAR_EV_KEY) ? v->ev[index - DMV_VAR_EV_CONTACT] : 0;
    }
}

static inline int32_t read_int(struct libdmview* v, uint32_t index)
{
    if (index >= DMV_BUILTIN_BASE)
        return builtin_value(v, index);
    record(v, index / 32U, 1U << (index % 32U));
    return v->ints[index];
}

static inline int32_t v16(struct libdmview* v, const uint8_t* insn, unsigned i, unsigned off)
{
    return VARBIT(insn, i) ? read_int(v, rd16(insn + off)) : (int32_t)(int16_t)rd16(insn + off);
}

static inline int32_t v32(struct libdmview* v, const uint8_t* insn, unsigned i, unsigned off)
{
    return VARBIT(insn, i) ? read_int(v, rd16(insn + off)) : (int32_t)rd32(insn + off);
}

static inline const char* vstr(struct libdmview* v, const uint8_t* insn, unsigned i, unsigned off)
{
    uint16_t index = rd16(insn + off);
    if (!VARBIT(insn, i))
        return view_string(v, index);
    record(v, index / 32U, 1U << (index % 32U));
    return v->strs[index];
}

/* The paint of a drawing instruction's color operand: its color, or the
 * gradient (DMV_PAINT_GRADIENT) placed on the shape's rectangle x, y, w, h */
static inline void paint_of(struct libdmview* v, const uint8_t* insn, unsigned i, unsigned off, paint_t* paint,
                            int32_t x, int32_t y, int32_t w, int32_t h)
{
    uint32_t alpha = v->frames[v->depth].alpha;
    paint->alpha = alpha;
    if ((insn[3] & DMV_PAINT_GRADIENT) == 0)
    {
        uint32_t color = (uint32_t)v32(v, insn, i, off);
        if (alpha < 255u)
            color = (color & 0x00FFFFFFu) | ((((color >> 24) * alpha + 127u) / 255u) << 24);
        paint->color = color;
        paint->grad = NULL;
        return;
    }
    paint_gradient(paint, &v->gradients[rd32(insn + off)], v->stops, v->surface->format, x, y, w, h);
}

/* "Count: %d" with one %d / %x - "%02d", "%4x": padded to a width with
 * zeros or spaces - "%%" for '%' (validated by the assembler) */
static void format_into(char* out, size_t size, const char* format, int32_t n)
{
    static const char digits[] = "0123456789abcdef";
    size_t o = 0;
    for (const char* p = format; *p != '\0' && o + 1 < size; p++)
    {
        const char* c = p + 1;
        bool zeros = *c == '0';
        uint32_t width = 0;
        if (zeros)
            c++;
        while (*c >= '0' && *c <= '9' && width < FORMAT_MAX_WIDTH)
            width = width * 10U + (uint32_t)(*c++ - '0');
        if (*p != '%' || (*c != 'd' && *c != 'x' && !(*c == '%' && c == p + 1)))
        {
            out[o++] = *p;
            continue;
        }
        char conversion = *c;
        p = c;
        if (conversion == '%')
        {
            out[o++] = '%';
            continue;
        }
        char tmp[12];
        size_t t = 0;
        uint32_t base = (conversion == 'x') ? 16u : 10u;
        bool minus = conversion == 'd' && n < 0;
        uint32_t u = minus ? (uint32_t)(-(n + 1)) + 1u : (uint32_t)n;
        do
        {
            tmp[t++] = digits[u % base];
            u /= base;
        } while (u != 0);
        uint32_t length = (uint32_t)t + (minus ? 1U : 0U);
        if (minus && zeros && o + 1 < size)
            out[o++] = '-';
        for (; length < width && o + 1 < size; length++)
            out[o++] = zeros ? '0' : ' ';
        if (minus && !zeros && o + 1 < size)
            out[o++] = '-';
        while (t > 0 && o + 1 < size)
            out[o++] = tmp[--t];
    }
    out[o] = '\0';
}

/* ---- Actions ---- */

/* "cmd arg arg" -> a detached module run, split at spaces */
static void run_command(const char* line)
{
    char buffer[128];
    char* argv[16];
    int argc = 0;
    size_t len = strlen(line);
    if (len >= sizeof(buffer))
        len = sizeof(buffer) - 1U;
    memcpy(buffer, line, len);
    buffer[len] = '\0';
    for (char* p = buffer; *p != '\0' && argc < (int)(sizeof(argv) / sizeof(argv[0])); )
    {
        while (*p == ' ')
            *p++ = '\0';
        if (*p == '\0')
            break;
        argv[argc++] = p;
        while (*p != '\0' && *p != ' ')
            p++;
    }
    if (argc > 0)
        (void)Dmod_RunModuleDetached(argv[0], argc, argv, NULL);
}

static void set_goto(struct libdmview* v, const char* path)
{
    char* copy = Dmod_StrDup(path);
    if (copy == NULL)
        return;
    if (v->goto_path != NULL)
        Dmod_Free(v->goto_path);
    v->goto_path = copy;
}

static void scroll_to(struct libdmview* v, uint16_t box, int32_t x, int32_t y)
{
    rbox_t* b = &v->boxes[box];
    int32_t max_x = b->cw - (b->bounds.x1 - b->bounds.x0), max_y = b->ch - (b->bounds.y1 - b->bounds.y0);
    x = (x > max_x) ? max_x : x;
    y = (y > max_y) ? max_y : y;
    x = (x < 0) ? 0 : x;
    y = (y < 0) ? 0 : y;
    if (x == b->sx && y == b->sy)
        return;
    b->sx = x;
    b->sy = y;
    view_mark_dirty(v, (int32_t)box);
    view_invalidate_deps(v, v->dep_words - 1U, DEP_SCROLL);
    if (b->handlers[DMV_EVENT_SCROLLED] != DMV_NONE)
    {
        b->scrolled = true;             /* (run after what moved it: not inside a handler) */
        v->any_scrolled = true;
    }
}

void view_scroll_to(struct libdmview* v, uint16_t box, int32_t x, int32_t y)
{
    scroll_to(v, box, x, y);
}

/* ---- Boxes ---- */

static void enter_box(struct libdmview* v, const uint8_t* insn)
{
    uint16_t index = rd16(insn + OPOFF(BOX, 0));
    rbox_t* b = &v->boxes[index];
    frame_t* parent = &v->frames[v->depth];

    /* Geometry is read in the parent's context - a variable in it makes
     * the parent depend on it */
    int32_t x = parent->ox + v16(v, insn, 1, OPOFF(BOX, 1));
    int32_t y = parent->oy + v16(v, insn, 2, OPOFF(BOX, 2));
    int32_t w = v16(v, insn, 3, OPOFF(BOX, 3));
    int32_t h = v16(v, insn, 4, OPOFF(BOX, 4));

    b->bounds.x0 = x;
    b->bounds.y0 = y;
    b->bounds.x1 = x + ((w > 0) ? w : 0);
    b->bounds.y1 = y + ((h > 0) ? h : 0);
    /* What is on the screen does not depend on the area being redrawn */
    b->clip = rect_and(b->bounds, &parent->view_clip);
    b->parent_ox = parent->ox;
    b->parent_oy = parent->oy;
    b->parent_clip = parent->view_clip;
    b->flags = (uint8_t)((b->flags | BOXF_VISIBLE) & ~BOXF_DIRTY);
    frame_t* f = &v->frames[++v->depth];
    f->ox = x;
    f->oy = y;
    f->clip = rect_and(b->bounds, &parent->clip);
    f->view_clip = b->clip;
    f->box = index;
    f->alpha = parent->alpha;
    /* A clipped box won't read its paint operands during this pass. Keep
     * those dependencies, and accumulate them across bands of a redraw. */
    if (!v->band_cull && !rect_empty(&f->clip) && f->alpha != 0)
        clear_deps(v, (uint32_t)index);
    if (v->drawing)
        b->seen = (uint8_t)((parent->alpha > 255u) ? 255u : parent->alpha);
}

/* ---- The interpreter ---- */

/* A band after the first: whether the box of `insn` - where the first band found it - misses the clip, and so is
 * skipped with all that is in it (`next` past its END); the box that hides what is beneath is never skipped */
static bool box_outside(struct libdmview* v, const uint8_t* insn, const frame_t* f, uint32_t* next)
{
    uint16_t index = rd16(insn + OPOFF(BOX, 0));
    if (index >= v->box_count || (int32_t)index == v->occluder)
        return false;
    const rbox_t* b = &v->boxes[index];
    rect_t in = rect_and(b->bounds, &f->clip);
    if (!rect_empty(&in))
        return false;
    const uint8_t* end = v->code + (uint32_t)b->end * DMV_CODE_WORD;
    if (end[0] != DMV_OP_END)
        return false;
    *next = (uint32_t)b->end * DMV_CODE_WORD + end[1];
    return true;
}

static void run(struct libdmview* v, uint32_t pc, bool box_region)
{
    uint16_t calls[MAX_CALL_DEPTH];
    uint32_t call_depth = 0;
    const libdmview_surface_t* s = v->surface;
    paint_t paint;

    for (uint32_t steps = MAX_STEPS; steps != 0; steps--)
    {
        const uint8_t* insn = v->code + pc;
        uint32_t next = pc + insn[1];
        frame_t* f = &v->frames[v->depth];
        bool draw = v->drawing && !rect_empty(&f->clip) && f->alpha != 0;

        switch (insn[0])
        {
            case DMV_OP_NOP:
                break;

            /* ---- Structure and flow ---- */
            case DMV_OP_BOX:
                if (v->band_cull && v->drawing && box_outside(v, insn, f, &next))
                    break;                      /* A later band: the box (all of it is clipped to it) is not in it */
                if (v->drawing)
                {
                    /* What was drawn before the box that hides it was drawn
                     * only where it shows; from here on everything */
                    if (v->occluder >= 0 && v->depth == 0 && rd16(insn + OPOFF(BOX, 0)) == (uint16_t)v->occluder)
                    {
                        v->frames[0].clip = v->occluder_clip;
                        v->occluder = -1;
                    }
                    enter_box(v, insn);
                }
                break;
            case DMV_OP_END:
                if (v->drawing && v->depth > 0)
                {
                    v->depth--;
                    if (box_region && v->depth == 0)
                        return;
                }
                break;
            case DMV_OP_JMP:
                next = rd16(insn + OPOFF(JMP, 0)) * DMV_CODE_WORD;
                break;
            case DMV_OP_CALL:
                if (call_depth == MAX_CALL_DEPTH)
                {
                    DMOD_LOG_ERROR("libdmview: calls nested too deep\n");
                    return;
                }
                calls[call_depth++] = (uint16_t)(next / DMV_CODE_WORD);
                next = rd16(insn + OPOFF(CALL, 0)) * DMV_CODE_WORD;
                break;
            case DMV_OP_RET:
                if (call_depth == 0)
                    return;
                next = calls[--call_depth] * DMV_CODE_WORD;
                break;
            case DMV_OP_JEQ:
            case DMV_OP_JNE:
            case DMV_OP_JLT:
            case DMV_OP_JLE:
            case DMV_OP_JGT:
            case DMV_OP_JGE:
            {
                int32_t a = v32(v, insn, 0, OPOFF(JEQ, 0)), b = v32(v, insn, 1, OPOFF(JEQ, 1));
                bool jump;
                switch (insn[0])
                {
                    case DMV_OP_JEQ: jump = a == b; break;
                    case DMV_OP_JNE: jump = a != b; break;
                    case DMV_OP_JLT: jump = a < b; break;
                    case DMV_OP_JLE: jump = a <= b; break;
                    case DMV_OP_JGT: jump = a > b; break;
                    default:         jump = a >= b; break;
                }
                if (jump)
                    next = rd16(insn + OPOFF(JEQ, 2)) * DMV_CODE_WORD;
                break;
            }
            case DMV_OP_SCROLL:
                if (v->drawing && f->box != ROOT)
                {
                    rbox_t* b = &v->boxes[f->box];
                    b->cw = v16(v, insn, 0, OPOFF(SCROLL, 0));
                    b->ch = v16(v, insn, 1, OPOFF(SCROLL, 1));
                    b->scroll_flags = insn[3];
                    f->ox -= b->sx;
                    f->oy -= b->sy;
                }
                break;
            case DMV_OP_FOCUS:
                break;
            case DMV_OP_OPACITY:
                if (v->drawing && v->depth > 0)
                {
                    /* The box's own opacity times the boxes' around it */
                    int32_t a = v16(v, insn, 0, OPOFF(OPACITY, 0));
                    a = (a < 0) ? 0 : (a > DMV_OPACITY_MAX) ? DMV_OPACITY_MAX : a;
                    f->alpha = (v->frames[v->depth - 1].alpha * (uint32_t)a + 127u) / 255u;
                    if (f->box != ROOT)
                        v->boxes[f->box].seen = (uint8_t)((f->alpha > 255u) ? 255u : f->alpha);
                }
                break;

            /* ---- Drawing ---- */
            case DMV_OP_FILL:
                if (draw)
                {
                    /* A gradient spans the whole box, whatever part of it is redrawn */
                    rect_t area = (f->box != ROOT) ? v->boxes[f->box].bounds
                                                   : (rect_t){ 0, 0, v->surface_w, v->surface_h };
                    paint_of(v, insn, 0, OPOFF(FILL, 0), &paint, area.x0, area.y0, area.x1 - area.x0, area.y1 - area.y0);
                    draw_rect(s, &f->clip, f->clip.x0, f->clip.y0, f->clip.x1 - f->clip.x0, f->clip.y1 - f->clip.y0, &paint);
                }
                break;
            case DMV_OP_RECT:
                if (draw)
                {
                    int32_t x = f->ox + v16(v, insn, 0, OPOFF(RECT, 0)), y = f->oy + v16(v, insn, 1, OPOFF(RECT, 1));
                    int32_t w = v16(v, insn, 2, OPOFF(RECT, 2)), h = v16(v, insn, 3, OPOFF(RECT, 3));
                    paint_of(v, insn, 4, OPOFF(RECT, 4), &paint, x, y, w, h);
                    draw_rect(s, &f->clip, x, y, w, h, &paint);
                }
                break;
            case DMV_OP_RRECT:
                if (draw)
                {
                    int32_t x = f->ox + v16(v, insn, 0, OPOFF(RRECT, 0)), y = f->oy + v16(v, insn, 1, OPOFF(RRECT, 1));
                    int32_t w = v16(v, insn, 2, OPOFF(RRECT, 2)), h = v16(v, insn, 3, OPOFF(RRECT, 3));
                    int32_t r = v16(v, insn, 4, OPOFF(RRECT, 4));
                    paint_of(v, insn, 5, OPOFF(RRECT, 5), &paint, x, y, w, h);
                    draw_rrect(s, &f->clip, x, y, w, h, r, &paint);
                }
                break;
            case DMV_OP_FRAME:
                if (draw)
                {
                    int32_t x = f->ox + v16(v, insn, 0, OPOFF(FRAME, 0)), y = f->oy + v16(v, insn, 1, OPOFF(FRAME, 1));
                    int32_t w = v16(v, insn, 2, OPOFF(FRAME, 2)), h = v16(v, insn, 3, OPOFF(FRAME, 3));
                    int32_t t = v16(v, insn, 4, OPOFF(FRAME, 4));
                    paint_of(v, insn, 5, OPOFF(FRAME, 5), &paint, x, y, w, h);
                    draw_frame(s, &f->clip, x, y, w, h, t, &paint);
                }
                break;
            case DMV_OP_RFRAME:
                if (draw)
                {
                    int32_t x = f->ox + v16(v, insn, 0, OPOFF(RFRAME, 0)), y = f->oy + v16(v, insn, 1, OPOFF(RFRAME, 1));
                    int32_t w = v16(v, insn, 2, OPOFF(RFRAME, 2)), h = v16(v, insn, 3, OPOFF(RFRAME, 3));
                    int32_t r = v16(v, insn, 4, OPOFF(RFRAME, 4)), t = v16(v, insn, 5, OPOFF(RFRAME, 5));
                    paint_of(v, insn, 6, OPOFF(RFRAME, 6), &paint, x, y, w, h);
                    draw_rframe(s, &f->clip, x, y, w, h, r, t, &paint);
                }
                break;
            case DMV_OP_LINE:
                if (draw)
                {
                    int32_t x0 = f->ox + v16(v, insn, 0, OPOFF(LINE, 0)), y0 = f->oy + v16(v, insn, 1, OPOFF(LINE, 1));
                    int32_t x1 = f->ox + v16(v, insn, 2, OPOFF(LINE, 2)), y1 = f->oy + v16(v, insn, 3, OPOFF(LINE, 3));
                    int32_t t = v16(v, insn, 4, OPOFF(LINE, 4));
                    /* A gradient spans the line's bounding box, brush included */
                    int32_t lx = ((x0 < x1) ? x0 : x1) - t / 2, ly = ((y0 < y1) ? y0 : y1) - t / 2;
                    paint_of(v, insn, 5, OPOFF(LINE, 5), &paint, lx, ly,
                             ((x0 < x1) ? x1 - x0 : x0 - x1) + t + 1, ((y0 < y1) ? y1 - y0 : y0 - y1) + t + 1);
                    draw_line(s, &f->clip, x0, y0, x1, y1, t, &paint);
                }
                break;
            case DMV_OP_CIRCLE:
                if (draw)
                {
                    int32_t cx = f->ox + v16(v, insn, 0, OPOFF(CIRCLE, 0)), cy = f->oy + v16(v, insn, 1, OPOFF(CIRCLE, 1));
                    int32_t r = v16(v, insn, 2, OPOFF(CIRCLE, 2));
                    paint_of(v, insn, 3, OPOFF(CIRCLE, 3), &paint, cx - r, cy - r, 2 * r, 2 * r);
                    draw_circle(s, &f->clip, cx, cy, r, &paint);
                }
                break;
            case DMV_OP_RING:
                if (draw)
                {
                    int32_t cx = f->ox + v16(v, insn, 0, OPOFF(RING, 0)), cy = f->oy + v16(v, insn, 1, OPOFF(RING, 1));
                    int32_t r = v16(v, insn, 2, OPOFF(RING, 2)), t = v16(v, insn, 3, OPOFF(RING, 3));
                    paint_of(v, insn, 4, OPOFF(RING, 4), &paint, cx - r, cy - r, 2 * r, 2 * r);
                    draw_ring(s, &f->clip, cx, cy, r, t, &paint);
                }
                break;
            case DMV_OP_BACKDROP_BLUR:
                if (v->drawing && f->alpha != 0)
                {
                    const int32_t x = f->ox + v16(v, insn, 0, OPOFF(BACKDROP_BLUR, 0)), y = f->oy + v16(v, insn, 1, OPOFF(BACKDROP_BLUR, 1));
                    const int32_t w = v16(v, insn, 2, OPOFF(BACKDROP_BLUR, 2)), h = v16(v, insn, 3, OPOFF(BACKDROP_BLUR, 3));
                    const int32_t sigma = v16(v, insn, 4, OPOFF(BACKDROP_BLUR, 4)), radius = v16(v, insn, 5, OPOFF(BACKDROP_BLUR, 5));
                    const rect_t box = { x, y, x + w, y + h };
                    const rect_t output = rect_and(box, &f->view_clip);
                    if (sigma <= 0 || rect_empty(&output))
                        break;

                    const int32_t blur = sigma < 128 ? sigma : 128;
                    const int32_t pad = 3 * blur;
                    const rect_t expanded = { output.x0 - pad, output.y0 - pad, output.x1 + pad, output.y1 + pad };
                    const rect_t screen = { 0, 0, v->surface_w, v->surface_h };
                    const rect_t sample = rect_and(expanded, &screen);
                    rect_add(&v->backdrop_bounds, &sample);
                    if (v->probing_backdrop)
                        break;
                    const rect_t damaged = rect_and(sample, &v->render_clip);
                    if (!rect_empty(&damaged))
                    {
                        if (damaged.x0 != sample.x0 || damaged.y0 != sample.y0 ||
                            damaged.x1 != sample.x1 || damaged.y1 != sample.y1)
                            v->full = true;     /* Newly visible filter: replay its whole background. */
                        else
                        {
                            /* A matching solid tint can be folded into the filter's resampling. */
                            const uint8_t* fill = v->code + next;
                            const bool fold = s->format == DMDRVI_GFX_PIXEL_FORMAT_RGB565 &&
                                              radius == 0 && f->alpha == 255U &&
                                              output.x0 == f->clip.x0 && output.y0 == f->clip.y0 &&
                                              output.x1 == f->clip.x1 && output.y1 == f->clip.y1 &&
                                              next < v->code_size && fill[0] == DMV_OP_FILL &&
                                              !VARBIT(fill, 0) && (fill[3] & DMV_PAINT_GRADIENT) == 0;
                            const uint32_t tint = fold ? rd32(fill + OPOFF(FILL, 0)) : 0;
                            if (draw_backdrop(v, &box, &output, &sample, blur, radius, f->alpha, tint) && fold)
                                next += fill[1];
                        }
                    }
                }
                break;
            case DMV_OP_TEXT:
                if (draw)
                {
                    int32_t x = f->ox + v16(v, insn, 0, OPOFF(TEXT, 0)), y = f->oy + v16(v, insn, 1, OPOFF(TEXT, 1));
                    int32_t w = v16(v, insn, 2, OPOFF(TEXT, 2)), h = v16(v, insn, 3, OPOFF(TEXT, 3));
                    const char* text = vstr(v, insn, 4, OPOFF(TEXT, 4));
                    paint_of(v, insn, 6, OPOFF(TEXT, 6), &paint, x, y, w, h);
                    draw_text(s, &f->clip, x, y, w, h, text, &v->fonts[rd16(insn + OPOFF(TEXT, 5))], &paint,
                              insn[3] & DMV_ALIGN_FLAGS_MASK);
                }
                break;
            case DMV_OP_IMAGE:
                if (draw)
                {
                    const image_t* im = images_get(v, pc, vstr(v, insn, 4, OPOFF(IMAGE, 4)));
                    if (im != NULL)
                        draw_image(s, &f->clip, f->ox + v16(v, insn, 0, OPOFF(IMAGE, 0)),
                                   f->oy + v16(v, insn, 1, OPOFF(IMAGE, 1)), v16(v, insn, 2, OPOFF(IMAGE, 2)),
                                   v16(v, insn, 3, OPOFF(IMAGE, 3)), im, f->alpha, insn[3] & DMV_ALIGN_FLAGS_MASK);
                }
                break;
            case DMV_OP_ICON:
                if (draw)
                {
                    int32_t x = f->ox + v16(v, insn, 0, OPOFF(ICON, 0)), y = f->oy + v16(v, insn, 1, OPOFF(ICON, 1));
                    int32_t w = v16(v, insn, 2, OPOFF(ICON, 2)), h = v16(v, insn, 3, OPOFF(ICON, 3));
                    const image_t* im = images_get(v, pc, vstr(v, insn, 4, OPOFF(ICON, 4)));
                    if (im != NULL)
                    {
                        paint_of(v, insn, 5, OPOFF(ICON, 5), &paint, x, y, w, h);
                        draw_icon(s, &f->clip, x, y, w, h, im, &paint, insn[3] & DMV_ALIGN_FLAGS_MASK);
                    }
                }
                break;

            /* ---- Variables ---- */
            case DMV_OP_SET:
            {
                uint16_t d = rd16(insn + OPOFF(SET, 0));
                if (v->vars[d].type == DMV_VAR_STR)
                {
                    uint16_t src = rd16(insn + OPOFF(SET, 1));
                    if (VARBIT(insn, 1))
                    {
                        record(v, src / 32U, 1U << (src % 32U));
                        if (src != d)
                            view_set_string(v, d, v->strs[src]);
                    }
                    else
                        view_set_string(v, d, view_string(v, rd32(insn + OPOFF(SET, 1))));
                }
                else
                    view_set_int(v, d, v32(v, insn, 1, OPOFF(SET, 1)));
                break;
            }
            case DMV_OP_ADD:
            case DMV_OP_SUB:
            case DMV_OP_MUL:
            case DMV_OP_DIV:
            case DMV_OP_MOD:
            case DMV_OP_MIN:
            case DMV_OP_MAX:
            {
                uint16_t d = rd16(insn + OPOFF(ADD, 0));
                int32_t a = read_int(v, d), n = v32(v, insn, 1, OPOFF(ADD, 1)), r;
                switch (insn[0])
                {
                    case DMV_OP_ADD: r = (int32_t)((uint32_t)a + (uint32_t)n); break;
                    case DMV_OP_SUB: r = (int32_t)((uint32_t)a - (uint32_t)n); break;
                    case DMV_OP_MUL: r = (int32_t)((uint32_t)a * (uint32_t)n); break;
                    case DMV_OP_DIV: r = (n == 0 || (n == -1 && a == INT32_MIN)) ? ((n == 0) ? 0 : a) : a / n; break;
                    case DMV_OP_MOD: r = (n == 0 || n == -1) ? 0 : a % n; break;
                    case DMV_OP_MIN: r = (a < n) ? a : n; break;
                    default:         r = (a > n) ? a : n; break;
                }
                view_set_int(v, d, r);
                break;
            }
            case DMV_OP_CLAMP:
            {
                uint16_t d = rd16(insn + OPOFF(CLAMP, 0));
                int32_t a = read_int(v, d), lo = v32(v, insn, 1, OPOFF(CLAMP, 1)), hi = v32(v, insn, 2, OPOFF(CLAMP, 2));
                view_set_int(v, d, (a < lo) ? lo : ((a > hi) ? hi : a));
                break;
            }
            case DMV_OP_TOGGLE:
            {
                uint16_t d = rd16(insn + OPOFF(TOGGLE, 0));
                view_set_int(v, d, (read_int(v, d) == 0) ? 1 : 0);
                break;
            }
            case DMV_OP_FORMAT:
            {
                char text[64];
                format_into(text, sizeof(text), vstr(v, insn, 1, OPOFF(FORMAT, 1)), v32(v, insn, 2, OPOFF(FORMAT, 2)));
                view_set_string(v, rd16(insn + OPOFF(FORMAT, 0)), text);
                break;
            }
            case DMV_OP_APPEND:
            {
                uint16_t d = rd16(insn + OPOFF(APPEND, 0));
                record(v, d / 32U, 1U << (d % 32U));
                view_append_string(v, d, vstr(v, insn, 1, OPOFF(APPEND, 1)));
                break;
            }

            /* ---- Input ---- */
            case DMV_OP_ON:
                if (v->drawing && f->box != ROOT)
                    v->boxes[f->box].handlers[rd16(insn + OPOFF(ON, 0))] = rd16(insn + OPOFF(ON, 1));
                break;

            /* ---- Actions (handlers only) ---- */
            case DMV_OP_REDRAW:
                if (!v->drawing)
                {
                    uint16_t box = rd16(insn + OPOFF(REDRAW, 0));
                    view_mark_dirty(v, (box == DMV_NONE) ? context_box(v) : (int32_t)box);
                }
                break;
            case DMV_OP_EXEC:
                if (!v->drawing)
                    run_command(vstr(v, insn, 0, OPOFF(EXEC, 0)));
                break;
            case DMV_OP_SIGNAL:
                if (!v->drawing)
                    (void)dmhaman_call_handler(vstr(v, insn, 0, OPOFF(SIGNAL, 0)), NULL);
                break;
            case DMV_OP_GOTO:
                if (!v->drawing)
                    set_goto(v, vstr(v, insn, 0, OPOFF(GOTO, 0)));
                break;
            case DMV_OP_SCROLLTO:
                if (!v->drawing)
                {
                    uint16_t index = rd16(insn + OPOFF(SCROLLTO, 0));
                    scroll_to(v, index, v16(v, insn, 1, OPOFF(SCROLLTO, 1)), v16(v, insn, 2, OPOFF(SCROLLTO, 2)));
                    if ((int32_t)index == v->scrolling)
                    {
                        /* Dragged meanwhile: the drag goes on from where the handler put it - the
                         * content under the finger as it is now */
                        v->scroll_sx = v->boxes[index].sx + (v->last_x - v->start_x);
                        v->scroll_sy = v->boxes[index].sy + (v->last_y - v->start_y);
                    }
                }
                break;
            case DMV_OP_RELOAD:
                if (!v->drawing)
                    images_reload(v, vstr(v, insn, 0, OPOFF(RELOAD, 0)));
                break;
            case DMV_OP_SETFOCUS:
                break;
            case DMV_OP_EMIT:
                if (!v->drawing)
                    claims_emit(v, vstr(v, insn, 0, OPOFF(EMIT, 0)), v32(v, insn, 1, OPOFF(EMIT, 1)));
                break;

            default:
                return;
        }
        pc = next;
    }
    DMOD_LOG_ERROR("libdmview: stopped a view running more than %u instructions\n", (unsigned)MAX_STEPS);
}

void exec_preload(struct libdmview* v)
{
    for (uint32_t i = 0; i < v->slot_count; i++)
    {
        const uint8_t* insn = v->code + v->slots[i].pc;
        const char* source = (insn[0] == DMV_OP_IMAGE) ? vstr(v, insn, 4, OPOFF(IMAGE, 4)) : vstr(v, insn, 4, OPOFF(ICON, 4));
        images_preload(v, &v->slots[i], source);
    }
}

void exec_handler(struct libdmview* v, int32_t box, uint16_t label)
{
    v->drawing = false;
    v->handler_box = box;
    v->depth = 0;
    run(v, label * DMV_CODE_WORD, false);
}

/* Draw `area` of the region of box `target` (ROOT: the whole view). */
/* What of `a` shows around `o` when that is one rectangle; false when it is
 * not (`o` in the middle of an edge, or not over `a`) */
static bool shows_around(const rect_t* a, const rect_t* o, rect_t* visible)
{
    *visible = *a;
    if (o->x0 <= a->x0 && o->x1 >= a->x1)
    {
        if (o->y0 <= a->y0 && o->y1 > a->y0)
            visible->y0 = (o->y1 < a->y1) ? o->y1 : a->y1;
        else if (o->y1 >= a->y1 && o->y0 < a->y1)
            visible->y1 = (o->y0 > a->y0) ? o->y0 : a->y0;
        else
            return false;
        return true;
    }
    if (o->y0 <= a->y0 && o->y1 >= a->y1)
    {
        if (o->x0 <= a->x0 && o->x1 > a->x0)
            visible->x0 = (o->x1 < a->x1) ? o->x1 : a->x1;
        else if (o->x1 >= a->x1 && o->x0 < a->x1)
            visible->x1 = (o->x0 > a->x0) ? o->x0 : a->x0;
        else
            return false;
        return true;
    }
    return false;
}

/* Boxes of the root that cover all their area with opaque pixels */
static bool hides_beneath(const rbox_t* b)
{
    return b->parent == ROOT && (b->flags & DMV_BOX_OPAQUE) != 0 && (b->flags & BOXF_TRANSLUCENT) == 0;
}

/*
 * A redraw of the root: the opaque box of the root that hides the most of
 * `area` - everything executed before its BOX is drawn only where it shows.
 * Where the boxes are this time (a box may move with a variable) a run of
 * the view without drawing finds out first. -1 when no box hides a part
 * that leaves one rectangle.
 */
static int32_t find_occluder(struct libdmview* v, const rect_t* area, rect_t* visible, bool rerun)
{
    bool any = false;
    for (uint32_t i = 0; i < v->box_count && !any; i++)
        any = hides_beneath(&v->boxes[i]);
    if (!any)
        return -1;

    v->occluder = -1;
    if (rerun)
    {
        frame_t* f = &v->frames[0];
        v->depth = 0;
        f->ox = 0;
        f->oy = 0;
        f->clip = (rect_t){ 0, 0, 0, 0 };   /* Nothing is drawn */
        f->view_clip = (rect_t){ 0, 0, v->surface_w, v->surface_h };
        f->box = ROOT;
        f->alpha = 255u;
        v->backdrop_bounds = (rect_t){ 0, 0, 0, 0 };
        v->probing_backdrop = v->has_backdrop;
        run(v, v->entry * DMV_CODE_WORD, false);
        v->probing_backdrop = false;
        /* An opaque layer could hide the source of a visible backdrop. */
        if (!rect_empty(&v->backdrop_bounds))
            return -1;
    }

    int32_t best = -1;
    int64_t best_area = (int64_t)(area->x1 - area->x0) * (area->y1 - area->y0);
    for (uint32_t i = 0; i < v->box_count; i++)
    {
        const rbox_t* b = &v->boxes[i];
        rect_t shown;
        if ((b->flags & BOXF_VISIBLE) == 0 || !hides_beneath(b) || !shows_around(area, &b->bounds, &shown))
            continue;
        int64_t left = rect_empty(&shown) ? 0 : (int64_t)(shown.x1 - shown.x0) * (shown.y1 - shown.y0);
        if (left < best_area)
        {
            best = (int32_t)i;
            best_area = left;
            *visible = shown;
        }
    }
    return best;
}

static void redraw_one(struct libdmview* v, int32_t target, const rect_t* area)
{
    rect_t screen = { 0, 0, v->surface_w, v->surface_h };
    frame_t* f = &v->frames[0];
    v->depth = 0;

    if (target == ROOT)
    {
        /* Everything is executed again (only `area` is drawn into) */
        rect_t clip = rect_and(screen, area), shown;
        int32_t occluder;
        if (v->band_cull)
            occluder = find_occluder(v, &clip, &shown, false);     /* (the boxes where the first band found them) */
        else
        {
            for (uint32_t i = 0; i < v->box_count; i++)
                v->boxes[i].flags &= (uint8_t)~(BOXF_VISIBLE | BOXF_DIRTY);
            occluder = find_occluder(v, &clip, &shown, true);
            for (uint32_t i = 0; i < v->box_count; i++)
                v->boxes[i].flags &= (uint8_t)~(BOXF_VISIBLE | BOXF_DIRTY);
        }
        v->depth = 0;
        f->ox = 0;
        f->oy = 0;
        f->clip = (occluder >= 0) ? shown : clip;
        f->view_clip = screen;
        f->box = ROOT;
        f->alpha = 255u;
        v->occluder = occluder;
        v->occluder_clip = clip;
        v->render_clip = clip;
        v->backdrop_bounds = (rect_t){ 0, 0, 0, 0 };
        run(v, v->entry * DMV_CODE_WORD, false);
        v->occluder = -1;
        return;
    }

    rbox_t* b = &v->boxes[target];
    for (uint32_t i = 0; i < v->box_count && !v->band_cull; i++)
    {
        if (v->boxes[i].begin >= b->begin && v->boxes[i].begin <= b->end)
            v->boxes[i].flags &= (uint8_t)~BOXF_VISIBLE;
    }
    f->ox = b->parent_ox;
    f->oy = b->parent_oy;
    f->clip = rect_and(rect_and(b->parent_clip, area), &screen);
    f->view_clip = b->parent_clip;
    f->box = b->parent;
    f->alpha = 255u;                    /* A redraw starts at an opaque box - none around it is translucent */
    run(v, b->begin * DMV_CODE_WORD, true);
}

/*
 * A box that changed but is not seen - a screen of a page behind the one
 * shown, its opacity 0 - draws nothing, yet redrawing it redraws what is
 * seen beneath it (a page's animations ran under the shown page all the
 * time). Unseen: a box around it was not seen when last drawn (when that
 * one's opacity changes, it is redrawn itself, with all inside it), or it
 * was not seen itself and its OPACITY still makes it so.
 */
static bool stays_unseen(struct libdmview* v, const rbox_t* b)
{
    for (int32_t p = b->parent; p != ROOT; p = v->boxes[p].parent)
    {
        if (v->boxes[p].seen == 0)
            return true;
    }
    if (b->seen != 0)
        return false;
    const uint8_t* insn = v->code + b->begin * DMV_CODE_WORD;
    const uint8_t* next = insn + insn[1];
    return next[0] == DMV_OP_OPACITY && v16(v, next, 0, OPOFF(OPACITY, 0)) <= 0;
}

/* `area` drawn: at once, or - banded - a few rows at a time into the band buffer, each handed on */
static void redraw(struct libdmview* v, int32_t target, const rect_t* area)
{
    /* A full redraw can rebuild the dependency table. Partial root redraws
     * still traverse the whole layout but paint only the damaged area. */
    if (target == ROOT && area->x0 == 0 && area->y0 == 0 &&
        area->x1 == v->surface_w && area->y1 == v->surface_h)
    {
        memset(v->deps, 0, (v->box_count + 1U) * v->dep_words * sizeof(uint32_t));
        memset(v->dep_counts, 0, v->dep_words * 32U * sizeof(uint16_t));
    }
    if (v->band_fn == NULL)
    {
        redraw_one(v, target, area);
        return;
    }
    const libdmview_surface_t* whole = v->surface;
    const uint32_t bpp = (whole->format == DMDRVI_GFX_PIXEL_FORMAT_RGB565) ? 2U : 4U;
    const uint32_t stride = (uint32_t)whole->width * bpp;
    for (int32_t y = area->y0; y < area->y1; y += (int32_t)v->band_rows)
    {
        v->band_cull = y != area->y0;
        rect_t part = *area;
        part.y0 = y;
        part.y1 = (y + (int32_t)v->band_rows < area->y1) ? y + (int32_t)v->band_rows : area->y1;
        libdmview_surface_t band = *whole;
        band.stride = stride;
        band.pixels = (uint8_t*)v->band_buf - (uintptr_t)((size_t)(uint32_t)y * stride);   /* rows are addressed as the view's */
        v->surface = &band;
        redraw_one(v, target, &part);
        libdmview_rect_t out = { (int16_t)part.x0, (int16_t)part.y0, (uint16_t)(part.x1 - part.x0),
                                 (uint16_t)(part.y1 - part.y0) };
        v->band_fn(v->band_user, &band, &out);
    }
    v->band_cull = false;
    v->surface = whole;
}

void exec_draw(struct libdmview* v, rect_t* changed)
{
    rect_t screen = { 0, 0, v->surface_w, v->surface_h };
    changed->x0 = changed->y0 = changed->x1 = changed->y1 = 0;
    v->drawing = true;

    if (v->full)
    {
        v->full = false;
        v->any_dirty = false;
        v->damage = (rect_t){ 0, 0, 0, 0 };
        redraw(v, ROOT, &screen);
        *changed = screen;
    }
    else if (v->any_dirty || !rect_empty(&v->damage))
    {
        /* An area asked for (libdmview_invalidate_rect()) is drawn with what is collected for the root */
        rect_t root_area = rect_and(v->damage, &screen);
        if (rect_empty(&root_area))
            root_area = (rect_t){ 0, 0, 0, 0 };
        v->damage = (rect_t){ 0, 0, 0, 0 };
        v->any_dirty = false;
        for (uint32_t i = 0; i < v->box_count && !v->full; i++)
        {
            rbox_t* b = &v->boxes[i];
            if ((b->flags & BOXF_DIRTY) == 0)
                continue;
            if ((b->flags & BOXF_VISIBLE) == 0 || stays_unseen(v, b))
            {
                b->flags &= (uint8_t)~BOXF_DIRTY;
                continue;
            }

            /* What lies beneath a box that does not cover itself - or that
             * moves - is its parent's: redraw upwards to an opaque box,
             * clipped to the area that changed */
            int32_t target = (int32_t)i;
            rect_t area = b->bounds;
            if ((b->flags & BOXF_GEOMETRY_VAR) != 0)
            {
                target = b->parent;
                area = (target == ROOT) ? screen : v->boxes[target].bounds;
            }
            if (v->has_backdrop)
                target = ROOT;
            while (target != ROOT && (v->boxes[target].flags & DMV_BOX_OPAQUE) == 0)
                target = v->boxes[target].parent;
            area = rect_and(area, &screen);
            if (target == ROOT)
            {
                /* Collected: the whole view is executed once for all of them */
                b->flags &= (uint8_t)~BOXF_DIRTY;
                rect_add(&root_area, &area);
                continue;
            }
            redraw(v, target, &area);
            rect_add(changed, &area);
        }
        if (v->full)
        {
            v->full = false;
            redraw(v, ROOT, &screen);
            *changed = screen;
        }
        else if (!rect_empty(&root_area))
        {
            const rect_t affected = rect_and(root_area, &v->backdrop_bounds);
            if (!rect_empty(&affected))
                rect_add(&root_area, &v->backdrop_bounds);
            redraw(v, ROOT, &root_area);
            if (v->full)
            {
                v->full = false;
                redraw(v, ROOT, &screen);
                *changed = screen;
            }
            else
                rect_add(changed, &root_area);
        }
    }
    v->drawing = false;
}
