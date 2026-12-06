#include "private.h"
#include "dmosi.h"
#include <errno.h>
#include <string.h>

/*
 * Display registry - the one state libdmview shares: services register
 * their displays, applications claim them for a view while they run.
 *
 * A claim remembers the pid of the process that made it, never a callback
 * or a pointer into it: when the process is gone, its claim is dropped the
 * next time the display is asked (libdmview_display_view()), and the display
 * goes back to the previous claim or the service's own view.
 *
 * A claim is also the channel between the application and its view: the
 * view's properties - read from the view file when it is claimed - and the
 * events it emits. The application writes properties into the claim; the
 * service's thread takes them into the view attached to the claim
 * (claims_apply(), from libdmview_update()), which is the only thread that
 * touches the view. Everything is found by the claim's id under g_lock -
 * nobody keeps a pointer to a claim but a thread waiting for its events,
 * which holds it (`waiters`) until it is done.
 *
 * Screen rent (libdmview_rent_*): a claim on top of a display may rent rectangles of its view. A rent
 * belongs to the claim (it is gone with it) and holds one more claim - the application's that took it,
 * which is not on the display's stack: it does not take the display, the service shows its view in the
 * rectangle. Such a claim is a channel like any other; find_claim() finds it too.
 */

#define DISPLAY_MAGIC   0x44535059u     /* 'DSPY' */

typedef struct
{
    char*       name;
    uint8_t     type;           /* dmv_var_type_t */
    uint16_t    capacity;       /* Strings */
    int32_t     ival;
    char*       sval;           /* capacity + 1 bytes */
    bool        pending;        /* Set by the application, not in the view yet */
} prop_t;

struct rent;

typedef struct claim
{
    uint32_t                    id;
    dmosi_process_id_t          pid;
    char*                       path;
    struct rent*                rents;          /* Rented out of its view, oldest first */
    uint32_t                    rent;           /* A claim in a rent: its id, else 0 */
    prop_t*                     props;
    uint32_t                    prop_count;
    bool                        pending;        /* A property is */

    libdmview_event_t           events[LIBDMVIEW_EVENT_QUEUE];
    uint32_t                    first, count;   /* Queue */
    uint32_t                    dropped;        /* Since the last event taken */
    dmosi_semaphore_t           ready;          /* One post per queued event */
    uint32_t                    waiters;        /* Threads in libdmview_wait_event() */
    bool                        released;       /* Out of its display, freed by the last waiter */
} claim_t;

typedef struct rent
{
    struct rent*                next;
    uint32_t                    id;
    struct libdmview_display*   display;
    claim_t*                    owner;
    claim_t*                    child;          /* The application's claim, NULL: nobody */
    libdmview_rect_t            rect;
    char*                       startup_path;   /* Optional view rendered before the child */
    prop_t*                     startup;        /* Optional owner property cleared by the compositor */
    bool                        presented;      /* A frame of the current child reached the display */
    bool                        visible;
    bool                        focus;
    uint16_t                    escape;
    dmosi_process_id_t          bound;          /* The only process that may take it, 0: any */
} rent_t;

struct libdmview_display
{
    uint32_t                    magic;
    struct libdmview_display*   next;
    char*                       name;
    uint32_t                    generation;
    uint32_t                    rent_generation;
    claim_t**                   claims;     /* Oldest first */
    uint32_t                    count;
    uint32_t                    capacity;
};

static dmosi_mutex_t                g_lock;
static struct libdmview_display*    g_displays;     /* Newest first */
static uint32_t                     g_next_claim = 1;
static uint32_t                     g_next_rent = 1;

int claims_init(void)
{
    g_lock = dmosi_mutex_create(false);
    return (g_lock != NULL) ? 0 : -ENOMEM;
}

void claims_deinit(void)
{
    while (g_displays != NULL)
        libdmview_display_unregister(g_displays);
    if (g_lock != NULL)
        dmosi_mutex_destroy(g_lock);
    g_lock = NULL;
}

static bool is_display(libdmview_display_t d)
{
    return d != NULL && d->magic == DISPLAY_MAGIC;
}

static dmosi_process_id_t current_pid(void)
{
    dmosi_process_t process = dmosi_process_current();
    return (process != NULL) ? dmosi_process_get_id(process) : 0;
}

/* ---- Claims ---- */

static void claim_free(claim_t* c)
{
    for (uint32_t i = 0; i < c->prop_count; i++)
    {
        Dmod_Free(c->props[i].name);
        if (c->props[i].sval != NULL)
            Dmod_Free(c->props[i].sval);
    }
    if (c->props != NULL)
        Dmod_Free(c->props);
    if (c->ready != NULL)
        dmosi_semaphore_destroy(c->ready);
    if (c->path != NULL)
        Dmod_Free(c->path);
    Dmod_Free(c);
}

/* Out of its display; freed now, or by the last thread waiting for its events. Under g_lock */
static void claim_release(claim_t* c)
{
    if (c->waiters > 0)
    {
        c->released = true;
        (void)dmosi_semaphore_post(c->ready, 1);   /* (room: one more than the queue) */
    }
    else
        claim_free(c);
}

/* An event for the application of a claim, as the view's EMIT gives it; the oldest goes when the queue is full. Under g_lock */
static void queue_event(claim_t* c, const char* name, int32_t value)
{
    if (c == NULL || c->released)
        return;
    bool full = c->count == LIBDMVIEW_EVENT_QUEUE;
    if (full)
    {
        /* The oldest goes - its post stays for the new one */
        c->first = (c->first + 1U) % LIBDMVIEW_EVENT_QUEUE;
        c->count--;
        c->dropped++;
    }
    libdmview_event_t* e = &c->events[(c->first + c->count) % LIBDMVIEW_EVENT_QUEUE];
    strncpy(e->name, name, sizeof(e->name) - 1U);
    e->name[sizeof(e->name) - 1U] = '\0';
    e->value = value;
    e->dropped = 0;
    c->count++;
    if (!full)
        (void)dmosi_semaphore_post(c->ready, 1);
}

/* A rent and the application in it go with the claim that rented it. Under g_lock */
static void destroy_rents(claim_t* owner)
{
    while (owner->rents != NULL)
    {
        rent_t* r = owner->rents;
        owner->rents = r->next;
        if (r->child != NULL)
            claim_release(r->child);
        Dmod_Free(r->startup_path);
        Dmod_Free(r);
    }
}

static void drop_claim(struct libdmview_display* d, uint32_t i)
{
    claim_t* c = d->claims[i];
    memmove(&d->claims[i], &d->claims[i + 1], (d->count - i - 1U) * sizeof(claim_t*));
    d->count--;
    d->generation++;
    if (c->rents != NULL)
        d->rent_generation++;
    destroy_rents(c);
    claim_release(c);
}

/* The claim with this id - on a display, or an application's in a rent; under g_lock */
static claim_t* find_claim(uint32_t id)
{
    for (struct libdmview_display* d = g_displays; d != NULL; d = d->next)
    {
        for (uint32_t i = 0; i < d->count; i++)
        {
            if (d->claims[i]->id == id)
                return d->claims[i];
            for (rent_t* r = d->claims[i]->rents; r != NULL; r = r->next)
            {
                if (r->child != NULL && r->child->id == id)
                    return r->child;
            }
        }
    }
    return NULL;
}

/* The rent with this id, whose claim is on a display; under g_lock */
static rent_t* find_rent(uint32_t id)
{
    for (struct libdmview_display* d = g_displays; d != NULL; d = d->next)
    {
        for (uint32_t i = 0; i < d->count; i++)
        {
            for (rent_t* r = d->claims[i]->rents; r != NULL; r = r->next)
            {
                if (r->id == id)
                    return r;
            }
        }
    }
    return NULL;
}

/* The rent an application's claim is in; under g_lock */
static rent_t* find_rent_of(uint32_t claim)
{
    rent_t* r = NULL;
    for (struct libdmview_display* d = g_displays; d != NULL && r == NULL; d = d->next)
    {
        for (uint32_t i = 0; i < d->count && r == NULL; i++)
        {
            for (rent_t* o = d->claims[i]->rents; o != NULL; o = o->next)
            {
                if (o->child != NULL && o->child->id == claim)
                {
                    r = o;
                    break;
                }
            }
        }
    }
    return r;
}

/* The application is gone from the rent (it released the claim, ended, or the rent was taken back): the owner is told. Under g_lock */
static void rent_drop_child(rent_t* r)
{
    claim_release(r->child);
    r->child = NULL;
    r->display->rent_generation++;
    queue_event(r->owner, "rent.closed", (int32_t)r->id);
}

static bool rects_overlap(const libdmview_rect_t* a, const libdmview_rect_t* b)
{
    return (int32_t)a->x < (int32_t)b->x + b->w && (int32_t)b->x < (int32_t)a->x + a->w &&
           (int32_t)a->y < (int32_t)b->y + b->h && (int32_t)b->y < (int32_t)a->y + a->h;
}

static prop_t* find_prop(claim_t* c, const char* name)
{
    for (uint32_t i = 0; c != NULL && name != NULL && i < c->prop_count; i++)
    {
        if (strcmp(c->props[i].name, name) == 0)
            return &c->props[i];
    }
    return NULL;
}

/* ---- The properties of a view file ---- */

static int file_read(void* ctx, uint32_t offset, void* buffer, size_t size)
{
    if (Dmod_FileSeek(ctx, (Dmod_FileOffset_t)offset, DMOD_SEEK_SET) != 0)
        return -EIO;
    return (Dmod_FileRead(buffer, 1, size, ctx) == size) ? 0 : -EIO;
}

static bool read_at(void* f, uint32_t offset, void* buffer, size_t size)
{
    return file_read(f, offset, buffer, size) == 0;
}

/* String `index` of the table at `table` (a valid view: it is terminated); allocated */
static char* read_string(void* f, uint32_t table, uint32_t index)
{
    uint8_t w[4];
    if (!read_at(f, table + index * 4U, w, sizeof(w)))
        return NULL;
    uint32_t at = table + rd32(w);
    size_t len = 0, size = 32;
    char* s = Dmod_Malloc(size);
    while (s != NULL)
    {
        if (len + 1U >= size)
        {
            char* bigger = Dmod_Realloc(s, size * 2U);
            if (bigger == NULL)
                break;
            s = bigger;
            size *= 2U;
        }
        if (!read_at(f, at + (uint32_t)len, s + len, 1))
            break;
        if (s[len] == '\0')
            return s;
        len++;
    }
    if (s != NULL)
        Dmod_Free(s);
    return NULL;
}

/* The `.prop` variables of the view at `path` - none when it cannot be read or is not valid */
static void load_props(claim_t* c, const char* path)
{
    size_t size = 0;
    void* f = Dmod_FileOpen(path, "rb");
    if (f == NULL || !Dmod_FileSizeToSizeT(Dmod_FileSize(f), &size) || size > 0xFFFFFFFFu)
    {
        if (f != NULL)
            Dmod_FileClose(f);
        return;
    }
    dmv_input_t in = { file_read, f, (uint32_t)size };
    uint8_t h[DMV_HEADER_SIZE_0_1];
    if (dmv_validate(&in, NULL) != DMV_VALID || !read_at(f, 0, h, sizeof(h)) || rd16(h + 6) < 6)
    {
        Dmod_FileClose(f);
        return;
    }
    uint32_t strings = rd32(h + 32), vars = rd32(h + 40), var_count = rd32(h + 44);
    for (uint32_t pass = 0; pass < 2; pass++)
    {
        /* Counted first, then read */
        uint32_t n = 0;
        for (uint32_t i = 0; i < var_count; i++)
        {
            uint8_t p[sizeof(dmv_var_t)];
            if (!read_at(f, vars + i * (uint32_t)sizeof(dmv_var_t), p, sizeof(p)) || (p[1] & DMV_VARF_PROP) == 0)
                continue;
            if (pass == 1)
            {
                prop_t* prop = &c->props[n];
                prop->type = p[0];
                prop->capacity = rd16(p + 2);
                prop->name = read_string(f, strings, rd16(p + 6));
                if (prop->type == DMV_VAR_STR)
                {
                    char* init = read_string(f, strings, rd32(p + 8));
                    prop->sval = Dmod_Malloc((size_t)prop->capacity + 1U);
                    if (prop->sval != NULL)
                    {
                        strncpy(prop->sval, (init != NULL) ? init : "", prop->capacity);
                        prop->sval[prop->capacity] = '\0';
                    }
                    if (init != NULL)
                        Dmod_Free(init);
                }
                else
                    prop->ival = (int32_t)rd32(p + 8);
                if (prop->name == NULL || (prop->type == DMV_VAR_STR && prop->sval == NULL))
                {
                    if (prop->name != NULL)
                        Dmod_Free(prop->name);
                    if (prop->sval != NULL)
                        Dmod_Free(prop->sval);
                    memset(prop, 0, sizeof(*prop));
                    continue;
                }
            }
            n++;
        }
        if (pass == 0)
        {
            if (n == 0 || (c->props = Dmod_Malloc(n * sizeof(prop_t))) == NULL)
                break;
            memset(c->props, 0, n * sizeof(prop_t));
        }
        else
            c->prop_count = n;
    }
    Dmod_FileClose(f);
}

/* ---- Displays ---- */

dmod_libdmview_api_declaration(1.0, libdmview_display_t, _display_register, ( const char* name ))
{
    if (name == NULL || g_lock == NULL)
        return NULL;
    struct libdmview_display* d = Dmod_Malloc(sizeof(*d));
    char* copy = Dmod_StrDup(name);
    if (d == NULL || copy == NULL)
    {
        if (d != NULL)
            Dmod_Free(d);
        if (copy != NULL)
            Dmod_Free(copy);
        return NULL;
    }
    memset(d, 0, sizeof(*d));
    d->magic = DISPLAY_MAGIC;
    d->name = copy;
    d->generation = 1;

    dmosi_mutex_lock(g_lock);
    for (struct libdmview_display* o = g_displays; o != NULL; o = o->next)
    {
        if (strcmp(o->name, name) == 0)
        {
            dmosi_mutex_unlock(g_lock);
            Dmod_Free(copy);
            Dmod_Free(d);
            return NULL;
        }
    }
    d->next = g_displays;
    g_displays = d;
    dmosi_mutex_unlock(g_lock);
    return d;
}

dmod_libdmview_api_declaration(1.0, void, _display_unregister, ( libdmview_display_t display ))
{
    if (!is_display(display) || g_lock == NULL)
        return;
    dmosi_mutex_lock(g_lock);
    for (struct libdmview_display** p = &g_displays; *p != NULL; p = &(*p)->next)
    {
        if (*p == display)
        {
            *p = display->next;
            break;
        }
    }
    while (display->count > 0)
        drop_claim(display, display->count - 1U);
    dmosi_mutex_unlock(g_lock);

    if (display->claims != NULL)
        Dmod_Free(display->claims);
    Dmod_Free(display->name);
    display->magic = 0;
    Dmod_Free(display);
}

dmod_libdmview_api_declaration(1.0, uint32_t, _display_generation, ( libdmview_display_t display ))
{
    return is_display(display) ? display->generation : 0;
}

/* Claims of processes that are gone - and applications gone from the rents of the rest; under g_lock */
static void drop_dead(struct libdmview_display* d)
{
    for (uint32_t i = d->count; i > 0; i--)
    {
        if (dmosi_process_find_by_id(d->claims[i - 1U]->pid) == NULL)
        {
            drop_claim(d, i - 1U);
            continue;
        }
        for (rent_t* r = d->claims[i - 1U]->rents; r != NULL; r = r->next)
        {
            if (r->child != NULL && dmosi_process_find_by_id(r->child->pid) == NULL)
                rent_drop_child(r);
        }
    }
}

dmod_libdmview_api_declaration(1.0, int, _display_view, ( libdmview_display_t display, uint32_t* generation, char* path, size_t size, size_t* length ))
{
    if (!is_display(display))
        return -EINVAL;

    dmosi_mutex_lock(g_lock);
    drop_dead(display);
    if (generation != NULL)
        *generation = display->generation;

    int ret = -ENOENT;
    if (display->count > 0)
    {
        const char* top = display->claims[display->count - 1U]->path;
        size_t len = strlen(top);
        if (length != NULL)
            *length = len;
        ret = -ERANGE;
        if (path != NULL && size > len)
        {
            memcpy(path, top, len + 1U);
            ret = 0;
        }
    }
    else if (length != NULL)
        *length = 0;
    dmosi_mutex_unlock(g_lock);
    return ret;
}

/* The rent called "<display>/<rent>"; under g_lock */
static rent_t* find_rent_by_name(const char* name)
{
    const char* slash = strrchr(name, '/');
    if (slash == NULL || slash == name || slash[1] == '\0')
        return NULL;
    uint32_t id = 0;
    for (const char* p = slash + 1; *p != '\0'; p++)
    {
        if (*p < '0' || *p > '9' || id > 0x0FFFFFFFu)
            return NULL;
        id = id * 10U + (uint32_t)(*p - '0');
    }
    rent_t* r = find_rent(id);
    size_t length = (size_t)(slash - name);
    if (r == NULL || strlen(r->display->name) != length || strncmp(r->display->name, name, length) != 0)
        return NULL;
    return r;
}

dmod_libdmview_api_declaration(1.0, int, _claim, ( const char* display, const char* view_path, uint32_t* claim ))
{
    if (view_path == NULL || claim == NULL || g_lock == NULL)
        return -EINVAL;
    claim_t* c = Dmod_Malloc(sizeof(*c));
    if (c == NULL)
        return -ENOMEM;
    memset(c, 0, sizeof(*c));
    c->path = Dmod_StrDup(view_path);
    c->ready = dmosi_semaphore_create(0, LIBDMVIEW_EVENT_QUEUE + 1U);
    c->pid = current_pid();
    if (c->path == NULL || c->ready == NULL)
    {
        claim_free(c);
        return -ENOMEM;
    }
    load_props(c, view_path);       /* (outside the lock: it reads the file) */

    dmosi_mutex_lock(g_lock);
    /* NULL: the first registered display - the last one in the list */
    struct libdmview_display* d = NULL;
    for (struct libdmview_display* o = g_displays; o != NULL; o = o->next)
    {
        if (display == NULL || strcmp(o->name, display) == 0)
            d = o;
        if (display != NULL && d != NULL)
            break;
    }
    if (d == NULL && display != NULL)
    {
        /* Not a display: the name of a rent, "<display>/<rent>" - the application takes the rectangle it was given */
        rent_t* r = find_rent_by_name(display);
        if (r != NULL)
        {
            int taken = 0;
            if (r->child != NULL && dmosi_process_find_by_id(r->child->pid) == NULL)
                rent_drop_child(r);                         /* (its application is gone) */
            if (r->bound != 0 && r->bound != c->pid)
                taken = -EACCES;
            else if (r->child != NULL)
                taken = -EBUSY;
            if (taken == 0)
            {
                c->id = g_next_claim++;
                c->rent = r->id;
                r->child = c;
                r->presented = false;
                r->display->rent_generation++;
                queue_event(r->owner, "rent.open", (int32_t)r->id);
                *claim = c->id;
            }
            dmosi_mutex_unlock(g_lock);
            if (taken != 0)
                claim_free(c);
            return taken;
        }
    }
    int ret = (d != NULL) ? 0 : -ENODEV;
    if (ret == 0 && d->count == d->capacity)
    {
        uint32_t capacity = d->capacity ? d->capacity * 2U : 4U;
        claim_t** p = Dmod_Realloc(d->claims, capacity * sizeof(claim_t*));
        if (p == NULL)
            ret = -ENOMEM;
        else
        {
            d->claims = p;
            d->capacity = capacity;
        }
    }
    if (ret == 0)
    {
        c->id = g_next_claim++;
        d->claims[d->count++] = c;
        d->generation++;
        *claim = c->id;
    }
    dmosi_mutex_unlock(g_lock);
    if (ret != 0)
        claim_free(c);
    return ret;
}

dmod_libdmview_api_declaration(1.0, int, _release, ( uint32_t claim ))
{
    if (g_lock == NULL)
        return -ENOENT;
    int ret = -ENOENT;
    dmosi_mutex_lock(g_lock);
    rent_t* in_rent = find_rent_of(claim);
    if (in_rent != NULL)
    {
        rent_drop_child(in_rent);               /* The application leaves its rent: the rent stays, empty */
        ret = 0;
    }
    for (struct libdmview_display* d = g_displays; d != NULL && ret != 0; d = d->next)
    {
        for (uint32_t i = 0; i < d->count; i++)
        {
            if (d->claims[i]->id == claim)
            {
                drop_claim(d, i);
                ret = 0;
                break;
            }
        }
    }
    dmosi_mutex_unlock(g_lock);
    return ret;
}

/* ---- The channel: the application's side ---- */

static int prop_set(uint32_t claim, const char* name, uint8_t type, int32_t ival, const char* sval)
{
    if (name == NULL || (type == DMV_VAR_STR && sval == NULL) || g_lock == NULL)
        return -EINVAL;
    dmosi_mutex_lock(g_lock);
    claim_t* c = find_claim(claim);
    prop_t* p = find_prop(c, name);
    int ret = (p == NULL) ? -ENOENT : (p->type != type) ? -EINVAL : 0;
    if (ret == 0)
    {
        if (type == DMV_VAR_STR)
        {
            strncpy(p->sval, sval, p->capacity);
            p->sval[p->capacity] = '\0';
        }
        else
            p->ival = ival;
        p->pending = true;
        c->pending = true;
    }
    dmosi_mutex_unlock(g_lock);
    return ret;
}

dmod_libdmview_api_declaration(1.0, int, _prop_set_int, ( uint32_t claim, const char* name, int32_t value ))
{
    return prop_set(claim, name, DMV_VAR_INT, value, NULL);
}

dmod_libdmview_api_declaration(1.0, int, _prop_set_string, ( uint32_t claim, const char* name, const char* value ))
{
    return prop_set(claim, name, DMV_VAR_STR, 0, value);
}

dmod_libdmview_api_declaration(1.0, int, _prop_get_int, ( uint32_t claim, const char* name, int32_t* value ))
{
    if (value == NULL || g_lock == NULL)
        return -EINVAL;
    dmosi_mutex_lock(g_lock);
    prop_t* p = find_prop(find_claim(claim), name);
    int ret = (p == NULL) ? -ENOENT : (p->type != DMV_VAR_INT) ? -EINVAL : 0;
    if (ret == 0)
        *value = p->ival;
    dmosi_mutex_unlock(g_lock);
    return ret;
}

dmod_libdmview_api_declaration(1.0, int, _prop_get_string, ( uint32_t claim, const char* name, char* value, size_t size ))
{
    if (value == NULL || size == 0 || g_lock == NULL)
        return -EINVAL;
    dmosi_mutex_lock(g_lock);
    prop_t* p = find_prop(find_claim(claim), name);
    int ret = (p == NULL) ? -ENOENT : (p->type != DMV_VAR_STR) ? -EINVAL : 0;
    if (ret == 0)
    {
        size_t len = strlen(p->sval);
        if (len >= size)
        {
            len = size - 1U;
            ret = -ERANGE;
        }
        memcpy(value, p->sval, len);
        value[len] = '\0';
    }
    dmosi_mutex_unlock(g_lock);
    return ret;
}

dmod_libdmview_api_declaration(1.0, int, _wait_event, ( uint32_t claim, libdmview_event_t* event, int32_t timeout_ms ))
{
    if (event == NULL || g_lock == NULL)
        return -EINVAL;
    dmosi_mutex_lock(g_lock);
    claim_t* c = find_claim(claim);
    if (c != NULL)
        c->waiters++;
    dmosi_mutex_unlock(g_lock);
    if (c == NULL)
        return -ENOENT;

    int ret = -ETIMEDOUT;
    if (dmosi_semaphore_wait(c->ready, 1, timeout_ms) == 0)
    {
        dmosi_mutex_lock(g_lock);
        if (c->released)
            ret = -ENOENT;
        else if (c->count > 0)
        {
            *event = c->events[c->first];
            event->dropped = c->dropped;
            c->dropped = 0;
            c->first = (c->first + 1U) % LIBDMVIEW_EVENT_QUEUE;
            c->count--;
            ret = 0;
        }
        dmosi_mutex_unlock(g_lock);
    }

    dmosi_mutex_lock(g_lock);
    c->waiters--;
    bool last = c->released && c->waiters == 0;
    if (c->released && c->waiters > 0)
        (void)dmosi_semaphore_post(c->ready, 1);   /* The next waiter learns it too */
    dmosi_mutex_unlock(g_lock);
    if (last)
        claim_free(c);
    return ret;
}

/* ---- The channel: the view's side (the service's thread) ---- */

/* The view is the one of claim `c` (NULL: of none): its properties and events go through it. Under g_lock */
static void attach_claim(struct libdmview* view, claim_t* c)
{
    view->claim = (c != NULL) ? c->id : 0;
    /* What the view holds is what the application reads - unless it set it meanwhile */
    for (uint32_t i = 0; c != NULL && i < view->var_count; i++)
    {
        const dmv_var_t* var = &view->vars[i];
        prop_t* p = ((var->flags & DMV_VARF_PROP) != 0) ? find_prop(c, view_string(view, var->env)) : NULL;
        if (p == NULL || p->pending || p->type != var->type)
            continue;
        if (p->type == DMV_VAR_STR)
        {
            strncpy(p->sval, view->strs[i], p->capacity);
            p->sval[p->capacity] = '\0';
        }
        else
            p->ival = view->ints[i];
    }
}

dmod_libdmview_api_declaration(1.0, int, _attach, ( libdmview_t view, libdmview_display_t display ))
{
    if (view == NULL || view->magic != VIEW_MAGIC || !is_display(display))
        return -EINVAL;
    dmosi_mutex_lock(g_lock);
    claim_t* c = (display->count > 0) ? display->claims[display->count - 1U] : NULL;
    attach_claim(view, c);
    dmosi_mutex_unlock(g_lock);
    return (c != NULL) ? 0 : -ENOENT;
}

dmod_libdmview_api_declaration(1.0, int, _rent_attach, ( libdmview_t view, uint32_t claim ))
{
    if (view == NULL || view->magic != VIEW_MAGIC || g_lock == NULL)
        return -EINVAL;
    dmosi_mutex_lock(g_lock);
    claim_t* c = find_claim(claim);
    if (c != NULL && c->rent == 0)
        c = NULL;                               /* (a claim on a display: that is libdmview_attach()) */
    attach_claim(view, c);
    dmosi_mutex_unlock(g_lock);
    return (c != NULL) ? 0 : -ENOENT;
}

/* A property the view changed itself */
void claims_publish(struct libdmview* v, uint32_t index)
{
    if (v->claim == 0 || g_lock == NULL)
        return;
    const dmv_var_t* var = &v->vars[index];
    dmosi_mutex_lock(g_lock);
    prop_t* p = find_prop(find_claim(v->claim), view_string(v, var->env));
    if (p != NULL && !p->pending && p->type == var->type)
    {
        if (p->type == DMV_VAR_STR)
        {
            strncpy(p->sval, v->strs[index], p->capacity);
            p->sval[p->capacity] = '\0';
        }
        else
            p->ival = v->ints[index];
    }
    dmosi_mutex_unlock(g_lock);
}

/* EMIT */
void claims_emit(struct libdmview* v, const char* name, int32_t value)
{
    if (v->claim == 0)
    {
        /* A view no claim owns (the service shows it itself): its events wait in the view for libdmview_take_event() */
        if (v->own_count == LIBDMVIEW_OWN_EVENTS)
        {
            v->own_first = (v->own_first + 1U) % LIBDMVIEW_OWN_EVENTS;
            v->own_count--;
        }
        libdmview_event_t* e = &v->own_events[(v->own_first + v->own_count) % LIBDMVIEW_OWN_EVENTS];
        strncpy(e->name, name, sizeof(e->name) - 1U);
        e->name[sizeof(e->name) - 1U] = '\0';
        e->value = value;
        e->dropped = 0;
        v->own_count++;
        return;
    }
    if (g_lock == NULL)
        return;
    dmosi_mutex_lock(g_lock);
    queue_event(find_claim(v->claim), name, value);
    dmosi_mutex_unlock(g_lock);
}

/* What the application set, into the view, with the view's .change handlers */
void claims_apply(struct libdmview* v)
{
    if (v->claim == 0 || g_lock == NULL)
        return;
    for (;;)
    {
        /* One property at a time, out of the lock: the handlers it runs may publish and emit */
        dmosi_mutex_lock(g_lock);
        claim_t* c = find_claim(v->claim);
        prop_t* p = NULL;
        for (uint32_t i = 0; c != NULL && c->pending && i < c->prop_count && p == NULL; i++)
        {
            if (c->props[i].pending)
                p = &c->props[i];
        }
        if (c != NULL && p == NULL)
            c->pending = false;
        int32_t ival = 0;
        char* sval = NULL;
        char* name = NULL;
        uint8_t type = 0;
        if (p != NULL)
        {
            p->pending = false;
            type = p->type;
            ival = p->ival;
            name = Dmod_StrDup(p->name);
            if (type == DMV_VAR_STR)
                sval = Dmod_StrDup(p->sval);
        }
        dmosi_mutex_unlock(g_lock);
        if (p == NULL)
            return;
        if (name == NULL || (type == DMV_VAR_STR && sval == NULL))
        {
            if (name != NULL)
                Dmod_Free(name);
            if (sval != NULL)
                Dmod_Free(sval);
            return;
        }

        for (uint32_t i = 0; i < v->var_count; i++)
        {
            const dmv_var_t* var = &v->vars[i];
            if ((var->flags & DMV_VARF_PROP) == 0 || var->type != type ||
                strcmp(view_string(v, var->env), name) != 0)
                continue;
            if (type == DMV_VAR_STR)
                view_set_string(v, i, sval);
            else
                view_set_int(v, i, ival);
            for (uint32_t k = 0; k < v->item_count; k++)
            {
                if (v->items[k].kind == DMV_ITEM_CHANGE && v->items[k].value == i)
                    exec_handler(v, ROOT, v->items[k].label);
            }
        }
        Dmod_Free(name);
        if (sval != NULL)
            Dmod_Free(sval);
    }
}

/* ---- Screen rent ---- */

/* The rent, if the calling process is the one of its owner: 0, else -ENOENT / -EPERM. Under g_lock */
static int owned_rent(uint32_t id, rent_t** out)
{
    rent_t* r = find_rent(id);
    if (r == NULL)
        return -ENOENT;
    if (r->owner->pid != current_pid())
        return -EPERM;
    *out = r;
    return 0;
}

/* Only visible rents occupy space on the display. Called under g_lock. */
static bool rect_taken(const claim_t* owner, const rent_t* except, const libdmview_rect_t* rect)
{
    for (const rent_t* o = owner->rents; o != NULL; o = o->next)
    {
        if (o != except && o->visible && rects_overlap(&o->rect, rect))
            return true;
    }
    return false;
}

static int32_t size_word(const libdmview_rect_t* rect)
{
    return (int32_t)(((uint32_t)rect->w << 16) | rect->h);
}

dmod_libdmview_api_declaration(1.0, int, _rent_create, ( uint32_t claim, const libdmview_rect_t* rect, uint32_t* rent ))
{
    if (rect == NULL || rent == NULL || rect->w == 0 || rect->h == 0 || g_lock == NULL)
        return -EINVAL;
    rent_t* r = Dmod_Malloc(sizeof(*r));
    if (r == NULL)
        return -ENOMEM;
    memset(r, 0, sizeof(*r));

    dmosi_mutex_lock(g_lock);
    claim_t* owner = NULL;
    struct libdmview_display* display = NULL;
    for (struct libdmview_display* d = g_displays; d != NULL && owner == NULL; d = d->next)
    {
        for (uint32_t i = 0; i < d->count; i++)
        {
            if (d->claims[i]->id == claim)
            {
                owner = d->claims[i];
                display = d;
                break;
            }
        }
    }
    int ret = 0;
    if (owner == NULL)
        ret = (find_claim(claim) != NULL) ? -EINVAL : -ENOENT;     /* (an application in a rent does not rent further) */
    else if (owner->pid != current_pid())
        ret = -EPERM;
    else if (rect_taken(owner, NULL, rect))
        ret = -EEXIST;
    if (ret == 0)
    {
        r->id = g_next_rent++;
        r->display = display;
        r->owner = owner;
        r->rect = *rect;
        r->visible = true;
        rent_t** tail = &owner->rents;
        while (*tail != NULL)
            tail = &(*tail)->next;
        *tail = r;
        display->rent_generation++;
        *rent = r->id;
    }
    dmosi_mutex_unlock(g_lock);
    if (ret != 0)
        Dmod_Free(r);
    return ret;
}

dmod_libdmview_api_declaration(1.0, int, _rent_name, ( uint32_t rent, char* name, size_t size ))
{
    if (name == NULL || size == 0 || g_lock == NULL)
        return -EINVAL;
    dmosi_mutex_lock(g_lock);
    rent_t* r = find_rent(rent);
    int ret = (r == NULL) ? -ENOENT : 0;
    if (r != NULL)
    {
        int n = Dmod_SnPrintf(name, size, "%s/%u", r->display->name, (unsigned)r->id);
        if (n < 0 || (size_t)n >= size)
            ret = -ERANGE;
    }
    dmosi_mutex_unlock(g_lock);
    return ret;
}

dmod_libdmview_api_declaration(1.0, int, _rent_bind, ( uint32_t rent, uint32_t pid ))
{
    if (g_lock == NULL)
        return -ENOENT;
    dmosi_mutex_lock(g_lock);
    rent_t* r = NULL;
    int ret = owned_rent(rent, &r);
    if (ret == 0)
        r->bound = (dmosi_process_id_t)pid;
    dmosi_mutex_unlock(g_lock);
    return ret;
}

dmod_libdmview_api_declaration(1.0, int, _rent_set_rect, ( uint32_t rent, const libdmview_rect_t* rect ))
{
    if (rect == NULL || rect->w == 0 || rect->h == 0 || g_lock == NULL)
        return -EINVAL;
    dmosi_mutex_lock(g_lock);
    rent_t* r = NULL;
    int ret = owned_rent(rent, &r);
    if (ret == 0 && r->visible && rect_taken(r->owner, r, rect))
        ret = -EEXIST;
    if (ret == 0)
    {
        bool resized = r->rect.w != rect->w || r->rect.h != rect->h;
        r->rect = *rect;
        r->display->rent_generation++;
        if (resized && r->child != NULL)
            queue_event(r->child, "rent.size", size_word(rect));
    }
    dmosi_mutex_unlock(g_lock);
    return ret;
}

dmod_libdmview_api_declaration(1.0, int, _rent_set_visible, ( uint32_t rent, bool visible ))
{
    if (g_lock == NULL)
        return -ENOENT;
    dmosi_mutex_lock(g_lock);
    rent_t* r = NULL;
    int ret = owned_rent(rent, &r);
    if (ret == 0 && visible && !r->visible && rect_taken(r->owner, r, &r->rect))
        ret = -EEXIST;
    if (ret == 0 && r->visible != visible)
    {
        r->visible = visible;
        r->display->rent_generation++;
        queue_event(r->child, "rent.visible", visible ? 1 : 0);
    }
    dmosi_mutex_unlock(g_lock);
    return ret;
}

dmod_libdmview_api_declaration(1.0, int, _rent_set_startup_view, ( uint32_t rent, const char* path ))
{
    if (g_lock == NULL || path == NULL || path[0] == '\0' || strlen(path) >= LIBDMVIEW_PATH_MAX)
        return -EINVAL;

    dmosi_mutex_lock(g_lock);
    rent_t* r = NULL;
    int ret = owned_rent(rent, &r);
    if (ret == 0)
    {
        if (r->startup_path != NULL || r->child != NULL)
            ret = -EBUSY;
        else
        {
            r->startup_path = Dmod_StrDup(path);
            if (r->startup_path == NULL)
                ret = -ENOMEM;
            else
                r->display->rent_generation++;
        }
    }
    dmosi_mutex_unlock(g_lock);
    return ret;
}

bool claims_rent_startup_view(uint32_t rent, char* path)
{
    dmosi_mutex_lock(g_lock);
    rent_t* r = find_rent(rent);
    const bool found = r != NULL && r->startup_path != NULL;
    if (found)
        strcpy(path, r->startup_path);
    dmosi_mutex_unlock(g_lock);
    return found;
}

dmod_libdmview_api_declaration(1.0, int, _rent_set_startup_property, ( uint32_t rent, const char* property ))
{
    if (g_lock == NULL || property == NULL)
        return -EINVAL;
    dmosi_mutex_lock(g_lock);
    rent_t* r = NULL;
    int ret = owned_rent(rent, &r);
    if (ret == 0)
    {
        prop_t* p = find_prop(r->owner, property);
        if (p == NULL || p->type != DMV_VAR_INT)
            ret = -EINVAL;
        else
            r->startup = p;
    }
    dmosi_mutex_unlock(g_lock);
    return ret;
}

/* Called by the compositor with a snapshot of the child. Ignore anything that changed since it was taken. */
bool claims_rent_prepare(uint32_t rent, uint32_t claim)
{
    dmosi_mutex_lock(g_lock);
    rent_t* r = find_rent(rent);
    bool clear = r != NULL && r->visible && r->child != NULL && r->child->id == claim && r->startup != NULL;
    if (clear)
    {
        r->startup->ival = 0;
        r->startup->pending = true;
        r->owner->pending = true;
        r->startup = NULL;
    }
    dmosi_mutex_unlock(g_lock);
    return clear;
}

void claims_rent_presented(uint32_t rent, uint32_t claim)
{
    dmosi_mutex_lock(g_lock);
    rent_t* r = find_rent(rent);
    if (r != NULL && r->child != NULL && r->child->id == claim && !r->presented)
    {
        r->presented = true;
        queue_event(r->owner, "rent.presented", (int32_t)rent);
    }
    dmosi_mutex_unlock(g_lock);
}

dmod_libdmview_api_declaration(1.0, int, _rent_set_focus, ( uint32_t rent, bool focus ))
{
    if (g_lock == NULL)
        return -ENOENT;
    dmosi_mutex_lock(g_lock);
    rent_t* r = NULL;
    int ret = owned_rent(rent, &r);
    if (ret == 0)
    {
        if (focus)
        {
            for (rent_t* o = r->owner->rents; o != NULL; o = o->next)
            {
                if (o != r && o->focus)
                {
                    o->focus = false;
                    queue_event(o->child, "rent.focus", 0);
                }
            }
        }
        if (r->focus != focus)
        {
            r->focus = focus;
            queue_event(r->child, "rent.focus", focus ? 1 : 0);
        }
        r->display->rent_generation++;
    }
    dmosi_mutex_unlock(g_lock);
    return ret;
}

dmod_libdmview_api_declaration(1.0, int, _rent_request_text, ( uint32_t claim, bool wanted ))
{
    if (g_lock == NULL)
        return -ENOENT;
    dmosi_mutex_lock(g_lock);
    rent_t* r = find_rent_of(claim);
    if (r != NULL)
        queue_event(r->owner, wanted ? "rent.text.on" : "rent.text.off", (int32_t)r->id);
    dmosi_mutex_unlock(g_lock);
    return (r != NULL) ? 0 : -ENOENT;
}

dmod_libdmview_api_declaration(1.0, int, _rent_set_escape, ( uint32_t rent, uint16_t key ))
{
    if (g_lock == NULL)
        return -ENOENT;
    dmosi_mutex_lock(g_lock);
    rent_t* r = NULL;
    int ret = owned_rent(rent, &r);
    if (ret == 0)
    {
        r->escape = key;
        r->display->rent_generation++;
    }
    dmosi_mutex_unlock(g_lock);
    return ret;
}

dmod_libdmview_api_declaration(1.0, int, _rent_release, ( uint32_t rent ))
{
    if (g_lock == NULL)
        return -ENOENT;
    dmosi_mutex_lock(g_lock);
    rent_t* r = NULL;
    int ret = owned_rent(rent, &r);
    if (ret == 0)
    {
        for (rent_t** p = &r->owner->rents; *p != NULL; p = &(*p)->next)
        {
            if (*p == r)
            {
                *p = r->next;
                break;
            }
        }
        r->display->rent_generation++;
        if (r->child != NULL)
            claim_release(r->child);        /* The application: -ENOENT from now on */
        Dmod_Free(r->startup_path);
        Dmod_Free(r);
    }
    dmosi_mutex_unlock(g_lock);
    return ret;
}

dmod_libdmview_api_declaration(1.0, int, _rent_get_size, ( uint32_t claim, uint16_t* width, uint16_t* height ))
{
    if (width == NULL || height == NULL || g_lock == NULL)
        return -EINVAL;
    dmosi_mutex_lock(g_lock);
    rent_t* r = find_rent_of(claim);
    if (r != NULL)
    {
        *width = r->rect.w;
        *height = r->rect.h;
    }
    dmosi_mutex_unlock(g_lock);
    return (r != NULL) ? 0 : -ENOENT;
}

dmod_libdmview_api_declaration(1.0, uint32_t, _display_rent_generation, ( libdmview_display_t display ))
{
    return is_display(display) ? display->rent_generation : 0;
}

dmod_libdmview_api_declaration(1.0, int, _display_rents, ( libdmview_display_t display, uint32_t* generation, libdmview_rent_info_t* out, uint32_t max, uint32_t* count ))
{
    if (!is_display(display) || count == NULL || (out == NULL && max != 0) || g_lock == NULL)
        return -EINVAL;
    dmosi_mutex_lock(g_lock);
    drop_dead(display);
    if (generation != NULL)
        *generation = display->rent_generation;
    uint32_t n = 0;
    if (display->count > 0)
    {
        for (const rent_t* r = display->claims[display->count - 1U]->rents; r != NULL && n < max; r = r->next)
        {
            libdmview_rent_info_t* info = &out[n++];
            memset(info, 0, sizeof(*info));
            info->id = r->id;
            info->rect = r->rect;
            info->visible = r->visible;
            info->focus = r->focus;
            info->escape = r->escape;
            if (r->child != NULL && strlen(r->child->path) < sizeof(info->path))
            {
                info->claim = r->child->id;
                strcpy(info->path, r->child->path);
            }
        }
    }
    *count = n;
    dmosi_mutex_unlock(g_lock);
    return 0;
}
