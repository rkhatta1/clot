#include "clot.h"
#include <gio/gunixfdlist.h>
#include <glib/gstdio.h>
#include <unistd.h>

#define BUS "org.freedesktop.portal.Desktop"
#define PATH "/org/freedesktop/portal/desktop"
#define CAST "org.freedesktop.portal.ScreenCast"

static GDBusConnection *Bus(void) {
    static GDBusConnection *bus;
    if (!bus) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
    return bus;
}

void Pump(double seconds) {
    double until = Now() + seconds;
    do {
        while (g_main_context_iteration(NULL, FALSE)) {}
        double left = until - Now();
        if (left > 0) g_usleep((gulong)(fmin(left, .002) * 1e6));
    } while (Now() < until);
}

typedef struct { bool done; guint32 code; GVariant *results; } Reply;

static void Response(GDBusConnection *c, const char *s, const char *p, const char *i, const char *n, GVariant *v, gpointer data) {
    Reply *r = data;
    if (r->done) return;
    g_variant_get(v, "(u@a{sv})", &r->code, &r->results);
    r->done = true;
}

// Portal calls answer through a Request object whose path is predictable, so
// subscribe before calling and no response can be missed.
static GVariant *Ask(const char *method, const char *session, const char *parent, GVariantBuilder *options, double timeout, char **error) {
    static unsigned serial;
    g_autofree char *token = g_strdup_printf("clot%d_%u", getpid(), ++serial);
    g_autofree char *sender = g_strdelimit(g_strdup(g_dbus_connection_get_unique_name(Bus()) + 1), ".", '_');
    g_autofree char *path = g_strdup_printf(PATH "/request/%s/%s", sender, token);
    g_variant_builder_add(options, "{sv}", "handle_token", g_variant_new_string(token));
    Reply reply = {0};
    guint sub = g_dbus_connection_signal_subscribe(Bus(), BUS, "org.freedesktop.portal.Request", "Response", path, NULL,
                                                   G_DBUS_SIGNAL_FLAGS_NONE, Response, &reply, NULL);
    GVariant *args = !session ? g_variant_new("(a{sv})", options)
                   : parent   ? g_variant_new("(osa{sv})", session, parent, options)
                              : g_variant_new("(oa{sv})", session, options);
    g_autoptr(GError) issue = NULL;
    g_autoptr(GVariant) handle = g_dbus_connection_call_sync(Bus(), BUS, PATH, CAST, method, args, NULL, 0, 30000, NULL, &issue);
    if (!handle) {
        *error = g_strdup_printf("Screen sharing portal: %s", issue->message);
    } else {
        double until = Now() + timeout;
        while (!reply.done && !ClotInterrupted && Now() < until) Pump(.01);
        if (ClotInterrupted) *error = g_strdup("Recording cancelled before start.");
        else if (!reply.done) *error = g_strdup("Nobody answered the screen sharing dialog.");
        else if (reply.code) *error = g_strdup(reply.code == 1 ? "The screen sharing dialog was cancelled." : "The desktop refused screen sharing.");
        if (!reply.done)
            g_dbus_connection_call(Bus(), BUS, path, "org.freedesktop.portal.Request", "Close", NULL, NULL, 0, 1000, NULL, NULL, NULL);
    }
    g_dbus_connection_signal_unsubscribe(Bus(), sub);
    if (*error) {
        if (reply.results) g_variant_unref(reply.results);
        return NULL;
    }
    return reply.results;
}

PortalInfo PortalProbe(void) {
    PortalInfo info = {0};
    if (!Bus()) return info;
    g_autoptr(GVariant) all = g_dbus_connection_call_sync(Bus(), BUS, PATH, "org.freedesktop.DBus.Properties", "GetAll",
        g_variant_new("(s)", CAST), G_VARIANT_TYPE("(a{sv})"), 0, 3000, NULL, NULL);
    if (!all) return info;
    g_autoptr(GVariant) d = g_variant_get_child_value(all, 0);
    g_variant_lookup(d, "version", "u", &info.version);
    g_variant_lookup(d, "AvailableCursorModes", "u", &info.cursors);
    g_variant_lookup(d, "AvailableSourceTypes", "u", &info.sources);
    info.screencast = info.sources != 0;
    return info;
}

// The restore token only lets clot reopen a source this user already approved.
static char *TokenPath(bool display) {
    g_autofree char *dir = g_build_filename(g_get_user_state_dir(), "clot", NULL);
    g_mkdir_with_parents(dir, 0700);
    return g_build_filename(dir, display ? "display.token" : "window.token", NULL);
}

static void Closed(GDBusConnection *c, const char *s, const char *p, const char *i, const char *n, GVariant *v, gpointer data) {
    ((Grant *)data)->closed = true;
}

static bool Negotiate(Grant *g, bool display, bool again, char **error) {
    // Test hook: record a node on the user's own PipeWire remote, such as a generated pattern.
    const char *node = g_getenv("CLOT_TEST_NODE");
    if (node) {
        g->node = (uint32_t)atoi(node);
        return true;
    }
    PortalInfo info = PortalProbe();
    unsigned type = display ? 1 : 2;
    if (!info.screencast) *error = g_strdup("No screen sharing portal is running. Install xdg-desktop-portal and your desktop's backend.");
    else if (!(info.sources & type)) *error = g_strdup(display ? "This desktop cannot share a display." : "This desktop cannot share single windows. Use --display.");
    g_autofree char *tokenPath = TokenPath(display);
    g_autofree char *token = NULL;
    if (!*error && again) {
        g_file_get_contents(tokenPath, &token, NULL, NULL);
        if (!token) *error = g_strdup("Nothing to reuse yet. Pick a source once without --again.");
    }
    if (*error) return false;

    GVariantBuilder o;
    g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
    g_autofree char *name = g_strdup_printf("clot%d", getpid());
    g_variant_builder_add(&o, "{sv}", "session_handle_token", g_variant_new_string(name));
    g_autoptr(GVariant) made = Ask("CreateSession", NULL, NULL, &o, 10, error);
    if (!made) return false;
    if (!g_variant_lookup(made, "session_handle", "s", &g->session)) {
        *error = g_strdup("The portal returned no session.");
        return false;
    }
    g->closedSignal = g_dbus_connection_signal_subscribe(Bus(), BUS, "org.freedesktop.portal.Session", "Closed", g->session, NULL, 0, Closed, g, NULL);

    g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&o, "{sv}", "types", g_variant_new_uint32(type));
    g_variant_builder_add(&o, "{sv}", "multiple", g_variant_new_boolean(FALSE));
    // Metadata (4) keeps the pointer out of the picture, so clot can draw a smooth one.
    g->cursor = info.cursors & 4;
    if (info.cursors) g_variant_builder_add(&o, "{sv}", "cursor_mode", g_variant_new_uint32(g->cursor ? 4 : info.cursors & 2 ? 2 : 1));
    if (info.version >= 4) {
        g_variant_builder_add(&o, "{sv}", "persist_mode", g_variant_new_uint32(2));
        if (token) g_variant_builder_add(&o, "{sv}", "restore_token", g_variant_new_string(token));
    }
    g_autoptr(GVariant) selected = Ask("SelectSources", g->session, NULL, &o, 10, error);
    if (!selected) return false;

    g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
    g_autoptr(GVariant) started = Ask("Start", g->session, "", &o, 600, error);
    if (!started) return false;
    g_autofree char *fresh = NULL;
    if (g_variant_lookup(started, "restore_token", "s", &fresh)) {
        g_file_set_contents_full(tokenPath, fresh, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, NULL);
    }
    g_autoptr(GVariant) streams = g_variant_lookup_value(started, "streams", G_VARIANT_TYPE("a(ua{sv})"));
    if (!streams || !g_variant_n_children(streams)) {
        *error = g_strdup("The portal shared no source.");
        return false;
    }
    g_autoptr(GVariant) props = NULL;
    g_variant_get_child(streams, 0, "(u@a{sv})", &g->node, &props);
    guint32 kind = 0;
    g_variant_lookup(props, "size", "(ii)", &g->width, &g->height);
    g_variant_lookup(props, "source_type", "u", &kind);
    g->monitor = kind == 1;

    g_autoptr(GUnixFDList) fds = NULL;
    g_autoptr(GError) issue = NULL;
    g_variant_builder_init(&o, G_VARIANT_TYPE_VARDICT);
    g_autoptr(GVariant) remote = g_dbus_connection_call_with_unix_fd_list_sync(Bus(), BUS, PATH, CAST, "OpenPipeWireRemote",
        g_variant_new("(oa{sv})", g->session, &o), G_VARIANT_TYPE("(h)"), 0, 10000, NULL, &fds, NULL, &issue);
    if (remote) {
        gint32 index;
        g_variant_get(remote, "(h)", &index);
        g->fd = g_unix_fd_list_get(fds, index, NULL);
    }
    if (g->fd < 0) {
        *error = g_strdup_printf("PipeWire: %s", issue ? issue->message : "no connection");
        return false;
    }
    return true;
}

Grant *PortalPick(bool display, bool again, char **error) {
    Grant *g = g_new0(Grant, 1);
    g->fd = -1;
    if (Negotiate(g, display, again, error)) return g;
    PortalRelease(g);
    return NULL;
}

void PortalRelease(Grant *g) {
    if (!g) return;
    if (g->closedSignal) g_dbus_connection_signal_unsubscribe(Bus(), g->closedSignal);
    if (g->session && !g->closed) {
        GVariant *r = g_dbus_connection_call_sync(Bus(), BUS, g->session, "org.freedesktop.portal.Session", "Close", NULL, NULL, 0, 1000, NULL, NULL);
        if (r) g_variant_unref(r);
    }
    if (g->fd >= 0) close(g->fd);
    g_free(g->session);
    g_free(g);
}
