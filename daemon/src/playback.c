/* SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#include "playback.h"
#include <glib.h>

#ifndef HAVE_PLAYBACK
Playback *playback_new(PlaybackStarted started, void *data)
{
    (void)started;
    (void)data;
    return NULL;
}
void playback_free(Playback *p) { (void)p; }
bool playback_active(Playback *p) { (void)p; return false; }
#else
#include <glib-unix.h>
#include <pipewire/pipewire.h>

/* Let a short UI sound finish, and coalesce state changes when a stream
 * moves to another output. A new stream still gets its own start event. */
#ifndef PLAYBACK_MIN_MS
#define PLAYBACK_MIN_MS 500
#endif
#define ROUTE_GRACE_MS 2000

struct Playback {
    PlaybackStarted started;
    void *data;
    struct pw_loop *loop;
    struct pw_context *context;
    struct pw_core *core;
    struct pw_registry *registry;
    struct spa_hook core_events, registry_events;
    GHashTable *nodes;
    guint source, retry;
    unsigned active;
};

typedef struct {
    Playback *owner;
    struct pw_node *node;
    struct spa_hook events;
    guint pending;
    bool running, announced, eligible;
    gint64 stopped;
} Stream;

static bool eligible(const struct spa_dict *props)
{
    if (props == NULL)
        return false;
    const char *role = spa_dict_lookup(props, PW_KEY_MEDIA_ROLE);
    const char *target = spa_dict_lookup(props, "target.object");
    return (!target || !*target || !strcmp(target, "-1")) &&
           !spa_atob(spa_dict_lookup(props, PW_KEY_NODE_VIRTUAL)) &&
           !spa_atob(spa_dict_lookup(props, PW_KEY_STREAM_MONITOR)) &&
           !spa_atob(spa_dict_lookup(props, "node.dont-move")) &&
           g_strcmp0(role, "Event") != 0 && g_strcmp0(role, "Notification") != 0 &&
           g_strcmp0(role, "Filter") != 0 && g_strcmp0(role, "DSP") != 0 &&
           g_strcmp0(role, "Production") != 0;
}

static gboolean announce(gpointer data)
{
    Stream *s = data;
    s->pending = 0;
    s->announced = true;
    s->owner->active++;
    if (s->stopped == 0 ||
        g_get_monotonic_time() - s->stopped >= (ROUTE_GRACE_MS + PLAYBACK_MIN_MS) * 1000)
        s->owner->started(s->owner->data);
    return G_SOURCE_REMOVE;
}

static void set_running(Stream *s, bool running)
{
    if (s->running == running)
        return;
    s->running = running;
    if (running) {
        s->pending = g_timeout_add(PLAYBACK_MIN_MS, announce, s);
    } else if (s->pending != 0) {
        g_source_remove(s->pending);
        s->pending = 0;
    } else if (s->announced) {
        s->owner->active--;
        s->announced = false;
        s->stopped = g_get_monotonic_time();
    }
}

static void node_info(void *data, const struct pw_node_info *info)
{
    Stream *s = data;
    if (info->props && (info->change_mask & PW_NODE_CHANGE_MASK_PROPS))
        s->eligible = eligible(info->props);
    if (info->change_mask & PW_NODE_CHANGE_MASK_STATE)
        set_running(s, info->state == PW_NODE_STATE_RUNNING && s->eligible);
    else if (!s->eligible)
        set_running(s, false);
}

static const struct pw_node_events node_events = {
    PW_VERSION_NODE_EVENTS, .info = node_info,
};

static void stream_free(gpointer data)
{
    Stream *s = data;
    set_running(s, false);
    spa_hook_remove(&s->events);
    pw_proxy_destroy((struct pw_proxy *)s->node);
    g_free(s);
}

static void global(void *data, uint32_t id, uint32_t permissions, const char *type,
                   uint32_t version, const struct spa_dict *props)
{
    (void)permissions;
    Playback *p = data;
    if (strcmp(type, PW_TYPE_INTERFACE_Node) != 0 || !props ||
        g_strcmp0(spa_dict_lookup(props, PW_KEY_MEDIA_CLASS), "Stream/Output/Audio") != 0)
        return;
    struct pw_node *node = pw_registry_bind(p->registry, id, type, MIN(version, PW_VERSION_NODE), 0);
    if (!node)
        return;
    Stream *s = g_new0(Stream, 1);
    s->owner = p;
    s->node = node;
    g_hash_table_insert(p->nodes, GUINT_TO_POINTER(id), s);
    pw_node_add_listener(node, &s->events, &node_events, s);
}

static void removed(void *data, uint32_t id)
{
    Playback *p = data;
    g_hash_table_remove(p->nodes, GUINT_TO_POINTER(id));
}

static const struct pw_registry_events registry_events = {
    PW_VERSION_REGISTRY_EVENTS, .global = global, .global_remove = removed,
};

static void close_monitor(Playback *p)
{
    g_hash_table_remove_all(p->nodes);
    if (p->registry) {
        spa_hook_remove(&p->registry_events);
        pw_proxy_destroy((struct pw_proxy *)p->registry);
        p->registry = NULL;
    }
    if (p->core) {
        spa_hook_remove(&p->core_events);
        pw_core_disconnect(p->core);
        p->core = NULL;
    }
}

static gboolean open_monitor(gpointer data);

static void core_error(void *data, uint32_t id, int seq, int res, const char *message)
{
    (void)seq;
    (void)message;
    Playback *p = data;
    if (id == PW_ID_CORE && res == -EPIPE && !p->retry)
        p->retry = g_timeout_add_seconds(3, open_monitor, p);
}

static const struct pw_core_events core_events = {
    PW_VERSION_CORE_EVENTS, .error = core_error,
};

static gboolean open_monitor(gpointer data)
{
    Playback *p = data;
    p->retry = 0;
    close_monitor(p);
    p->core = pw_context_connect(p->context, NULL, 0);
    if (p->core) {
        pw_core_add_listener(p->core, &p->core_events, &core_events, p);
        p->registry = pw_core_get_registry(p->core, PW_VERSION_REGISTRY, 0);
    }
    if (p->registry)
        pw_registry_add_listener(p->registry, &p->registry_events, &registry_events, p);
    else
        p->retry = g_timeout_add_seconds(5, open_monitor, p);
    return G_SOURCE_REMOVE;
}

static gboolean ready(int fd, GIOCondition condition, gpointer data)
{
    (void)fd;
    (void)condition;
    Playback *p = data;
    pw_loop_iterate(p->loop, 0);
    return G_SOURCE_CONTINUE;
}

Playback *playback_new(PlaybackStarted started, void *data)
{
    pw_init(NULL, NULL);
    Playback *p = g_new0(Playback, 1);
    p->nodes = g_hash_table_new_full(NULL, NULL, NULL, stream_free);
    p->started = started;
    p->data = data;
    p->loop = pw_loop_new(NULL);
    if (p->loop)
        p->context = pw_context_new(p->loop, NULL, 0);
    if (!p->context) {
        playback_free(p);
        return NULL;
    }
    pw_loop_enter(p->loop);
    p->source = g_unix_fd_add(pw_loop_get_fd(p->loop), G_IO_IN, ready, p);
    open_monitor(p);
    return p;
}

void playback_free(Playback *p)
{
    if (!p)
        return;
    if (p->retry)
        g_source_remove(p->retry);
    if (p->source)
        g_source_remove(p->source);
    close_monitor(p);
    g_hash_table_unref(p->nodes);
    if (p->context) {
        pw_context_destroy(p->context);
        pw_loop_leave(p->loop);
    }
    if (p->loop)
        pw_loop_destroy(p->loop);
    g_free(p);
}

bool playback_active(Playback *p)
{
    return p && p->active > 0;
}
#endif
