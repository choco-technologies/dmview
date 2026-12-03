#include "private.h"

/*
 * Approximate a Gaussian by three separable box passes. Downsampling the
 * source makes a broad blur cheaper. The output is interpolated back onto
 * the surface before the element paints its background and children.
 */
#define MAX_SAMPLES 65536U

static int32_t min32(int32_t a, int32_t b) { return a < b ? a : b; }
static int32_t max32(int32_t a, int32_t b) { return a > b ? a : b; }

static uint32_t pixel32(const uint8_t* row, int32_t x, bool rgb565)
{
    if (!rgb565)
        return ((const uint32_t*)row)[x];
    const uint16_t p = ((const uint16_t*)row)[x];
    return 0xFF000000U | (expand5(p >> 11) << 16) | (expand6((p >> 5) & 63U) << 8) | expand5(p & 31U);
}

static uint64_t channels(uint32_t color)
{
    const uint64_t rg = color & 0x00FF00FFU;
    const uint64_t ab = (color >> 8) & 0x00FF00FFU;
    return (rg & 255U) | ((ab & 255U) << 16) | ((rg >> 16) << 32) | ((ab >> 16) << 48);
}

static uint32_t average(uint64_t sum, uint32_t recip)
{
    uint32_t color = 0;
    for (unsigned i = 0; i < 4; i++)
    {
        const uint32_t channel = (((uint32_t)sum & 0xFFFFU) * recip + 32768U) >> 16;
        color |= channel << (8U * i);
        sum >>= 16;
    }
    return color;
}

static void blur_lines(const uint32_t* src, uint32_t* dst, int32_t lines, int32_t length,
                       int32_t along, int32_t across, int32_t radius)
{
    const uint32_t count = (uint32_t)(radius * 2 + 1);
    const uint32_t recip = (65536U + count / 2U) / count;
    for (int32_t line = 0; line < lines; line++, src += across, dst += across)
    {
        uint64_t sum = channels(src[0]) * (uint32_t)(radius + 1);
        for (int32_t i = 1; i <= radius; i++)
            sum += channels(src[min32(i, length - 1) * along]);
        for (int32_t i = 0; i < length; i++)
        {
            dst[i * along] = average(sum, recip);
            sum -= channels(src[max32(0, i - radius) * along]);
            sum += channels(src[min32(length - 1, i + radius + 1) * along]);
        }
    }
}

static uint32_t lerp(uint32_t a, uint32_t b, uint32_t weight)
{
    const uint32_t mask = 0x00FF00FFU;
    const uint32_t lo = (((a & mask) * (256U - weight) + (b & mask) * weight) >> 8) & mask;
    const uint32_t hi = ((((a >> 8) & mask) * (256U - weight) + ((b >> 8) & mask) * weight)) & 0xFF00FF00U;
    return lo | hi;
}

static void sample_backdrop(const libdmview_surface_t* surface, uint32_t* pixels, const rect_t* source,
                            int32_t step, int32_t width, int32_t height, bool rgb565)
{
    /* Four taps per downsampled cell precede the three low-pass passes. */
    const int32_t skip = max32(1, step / 2);
    for (int32_t y = 0; y < height; y++)
    {
        const int32_t y0 = source->y0 + y * step;
        const int32_t y1 = min32(y0 + step, source->y1);
        for (int32_t x = 0; x < width; x++)
        {
            const int32_t x0 = source->x0 + x * step;
            const int32_t x1 = min32(x0 + step, source->x1);
            uint64_t sum = 0;
            for (int32_t j = y0; j < y1; j += skip)
            {
                const uint8_t* row = (const uint8_t*)surface->pixels + (size_t)j * surface->stride;
                for (int32_t i = x0; i < x1; i += skip)
                    sum += channels(pixel32(row, i, rgb565));
            }
            const uint32_t count = (uint32_t)(((y1 - y0 + skip - 1) / skip) * ((x1 - x0 + skip - 1) / skip));
            pixels[y * width + x] = average(sum, (65536U + count / 2U) / count);
        }
    }
}

static void paint_blur(const libdmview_surface_t* surface, const uint32_t* pixels, const rect_t* box,
                       const rect_t* output, const rect_t* source, int32_t step, int32_t width,
                       int32_t height, int32_t radius, uint32_t alpha, bool rgb565)
{
    const int32_t inset = step / 2;
    const uint32_t shift = (uint32_t)__builtin_ctz((uint32_t)step);
    const int32_t fraction = step - 1;
    const uint32_t opacity = alpha + (alpha >> 7);
    for (int32_t y = output->y0; y < output->y1; y++)
    {
        const int32_t sy = max32(0, y - source->y0 - inset);
        const int32_t dy = max32(0, max32(box->y0 + radius - y, y - (box->y1 - 1 - radius)));
        const uint32_t yw = ((uint32_t)(sy & fraction) * 256U) >> shift;
        const uint32_t* row0 = pixels + (sy >> shift) * width;
        const uint32_t* row1 = pixels + min32((sy >> shift) + 1, height - 1) * width;
        uint8_t* row = (uint8_t*)surface->pixels + (size_t)y * surface->stride;
        int32_t previous = -1;
        uint32_t first = 0, second = 0;
        for (int32_t x = output->x0; x < output->x1; x++)
        {
            if (dy != 0)
            {
                const int32_t dx = max32(0, max32(box->x0 + radius - x, x - (box->x1 - 1 - radius)));
                if (dx != 0 && dx * dx + dy * dy > radius * radius)
                    continue;
            }
            const int32_t sx = max32(0, x - source->x0 - inset);
            const int32_t left = sx >> shift;
            if (left != previous)
            {
                const int32_t right = min32(left + 1, width - 1);
                first = previous >= 0 && left == previous + 1 ? second : lerp(row0[left], row1[left], yw);
                second = lerp(row0[right], row1[right], yw);
                previous = left;
            }
            const uint32_t xw = ((uint32_t)(sx & fraction) * 256U) >> shift;
            uint32_t color = lerp(first, second, xw);
            if (opacity != 256U)
                color = lerp(pixel32(row, x, rgb565), color, opacity);
            if (rgb565)
                ((uint16_t*)row)[x] = to_rgb565(color);
            else
                ((uint32_t*)row)[x] = color;
        }
    }
}

/* Interpolate four-pixel cells into RGB565 runs. Within one cell both
 * packed color pairs are affine, so advancing a pixel needs only adds. */
static void paint_blur_565(const libdmview_surface_t* surface, const uint32_t* pixels,
                           const rect_t* output, const rect_t* source, int32_t width, int32_t height)
{
    const uint32_t mask = 0x00FF00FFU;
    const int32_t origin = source->x0 + 2;
    for (int32_t y = output->y0; y < output->y1; y++)
    {
        const int32_t sy = max32(0, y - source->y0 - 2);
        const uint32_t weight = (uint32_t)(sy & 3) * 64U;
        const uint32_t* top = pixels + (sy >> 2) * width;
        const uint32_t* bottom = pixels + min32((sy >> 2) + 1, height - 1) * width;
        uint16_t* row = (uint16_t*)((uint8_t*)surface->pixels + (size_t)y * surface->stride);
        int32_t x = output->x0;
        int32_t column = max32(0, x - origin) >> 2;
        uint32_t left = lerp(top[column], bottom[column], weight);
        for (; x < min32(origin, output->x1); x++)
            row[x] = to_rgb565(left);
        while (x < output->x1)
        {
            const int32_t phase = (x - origin) & 3;
            const int32_t stop = min32(x + 4 - phase, output->x1);
            const int32_t next = min32(column + 1, width - 1);
            const uint32_t right = lerp(top[next], bottom[next], weight);
            const uint32_t l0 = left & mask, l1 = (left >> 8) & mask;
            const uint32_t d0 = (right & mask) - l0, d1 = ((right >> 8) & mask) - l1;
            uint32_t p0 = l0 * 4U + d0 * (uint32_t)phase, p1 = l1 * 4U + d1 * (uint32_t)phase;
            for (; x < stop; x++, p0 += d0, p1 += d1)
                row[x] = to_rgb565(((p0 >> 2) & mask) | ((p1 << 6) & 0xFF00FF00U));
            column = next;
            left = right;
        }
    }
}

bool draw_backdrop(struct libdmview* v, const rect_t* box, const rect_t* output, const rect_t* source,
                   int32_t sigma, int32_t radius, uint32_t alpha, uint32_t tint)
{
    const int32_t source_w = source->x1 - source->x0, source_h = source->y1 - source->y0;
    int32_t step = sigma >= 6 ? 4 : sigma >= 3 ? 2 : 1;
    int32_t width = (source_w + step - 1) / step, height = (source_h + step - 1) / step;
    while ((uint32_t)width > MAX_SAMPLES / (uint32_t)height)
    {
        step *= 2;
        width = (source_w + step - 1) / step;
        height = (source_h + step - 1) / step;
    }
    const size_t count = (size_t)width * (size_t)height;
    if (count > v->backdrop_capacity)
    {
        uint32_t* pixels = Dmod_Malloc(2U * count * sizeof(*pixels));
        if (pixels == NULL)
            return false;
        Dmod_Free(v->backdrop_pixels);
        v->backdrop_pixels = pixels;
        v->backdrop_capacity = count;
    }

    const bool rgb565 = v->surface->format == DMDRVI_GFX_PIXEL_FORMAT_RGB565;
    uint32_t* pixels = v->backdrop_pixels;
    uint32_t* scratch = pixels + count;
    sample_backdrop(v->surface, pixels, source, step, width, height, rgb565);
    const int32_t kernel = max32(1, min32(sigma / step, 127));
    for (unsigned pass = 0; pass < 3; pass++)
    {
        blur_lines(pixels, scratch, height, width, 1, width, kernel);
        blur_lines(scratch, pixels, width, height, width, 1, kernel);
    }
    radius = max32(0, min32(radius, min32(box->x1 - box->x0, box->y1 - box->y0) / 2));
    /* A uniform tint commutes with interpolation. Blend it at the smaller
     * resolution to avoid another read and write of every surface pixel. */
    if (tint >> 24)
        for (size_t i = 0; i < count; i++)
            pixels[i] = blend8888(pixels[i], tint);

    if (rgb565 && step == 4 && radius == 0 && alpha == 255U)
        paint_blur_565(v->surface, pixels, output, source, width, height);
    else
        paint_blur(v->surface, pixels, box, output, source, step, width, height, radius, alpha, rgb565);
    return true;
}
