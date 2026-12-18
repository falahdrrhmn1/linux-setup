/* fm1-nemo: memegang nama D-Bus org.freedesktop.FileManager1 dan meneruskan semua panggilan ke Nemo.
 *
 * xfdesktop membuka folder lewat nama ini, sedangkan ikon aplikasi lewat org.xfce.FileManager yang hanya
 * dimiliki Thunar. Thunar ikut mengambil nama ini begitu ia menyala, sehingga folder terbuka di Thunar.
 * Nama D-Bus milik yang datang duluan, jadi cukup dipegang di sini sebelum thunar.service mulai.
 */
#include <gio/gio.h>
#include <glib-unix.h>
#include <stddef.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define FM1 "org.freedesktop.FileManager1"
#define FM1_PATH "/org/freedesktop/FileManager1"
#define RETRY_MS 100
#define RETRY_MAX 50

static const char XML[] =
    "<node><interface name='" FM1 "'>"
    "<method name='ShowFolders'><arg type='as' direction='in'/><arg type='s' direction='in'/></method>"
    "<method name='ShowItems'><arg type='as' direction='in'/><arg type='s' direction='in'/></method>"
    "<method name='ShowItemProperties'><arg type='as' direction='in'/><arg type='s' direction='in'/></method>"
    "</interface></node>";

static GMainLoop *loop;
static int status;

typedef struct {
    GDBusMethodInvocation *inv;
    int tries;
} Call;

static gboolean forward (gpointer d);

static void
forwarded (GObject *src, GAsyncResult *res, gpointer d)
{
    Call *c = d;
    GError *e = NULL;
    GVariant *r = g_dbus_connection_call_finish (G_DBUS_CONNECTION (src), res, &e);
    if (r) {
        g_dbus_method_invocation_return_value (c->inv, r);
        g_variant_unref (r);
    } else if (c->tries++ < RETRY_MAX &&
               (g_error_matches (e, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD) ||
                g_error_matches (e, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_OBJECT) ||
                g_error_matches (e, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_INTERFACE))) {
        /* Nemo baru menyala dan belum mengekspor objeknya */
        g_error_free (e);
        g_timeout_add (RETRY_MS, forward, c);
        return;
    } else {
        g_warning ("Nemo: %s", e->message);
        g_dbus_method_invocation_take_error (c->inv, e);
    }
    g_free (c);
}

static gboolean
forward (gpointer d)
{
    Call *c = d;
    /* Nemo mengekspor objek ini di koneksinya sendiri walau bukan pemilik nama FM1 */
    g_dbus_connection_call (g_dbus_method_invocation_get_connection (c->inv), "org.Nemo", FM1_PATH, FM1,
                            g_dbus_method_invocation_get_method_name (c->inv),
                            g_dbus_method_invocation_get_parameters (c->inv),
                            NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, forwarded, c);
    return G_SOURCE_REMOVE;
}

static void
on_call (GDBusConnection *conn, const gchar *sender, const gchar *path, const gchar *iface, const gchar *method,
         GVariant *params, GDBusMethodInvocation *inv, gpointer ud)
{
    Call *c = g_new0 (Call, 1);
    c->inv = inv;
    forward (c);
}

static const GDBusInterfaceVTable VTABLE = { on_call, NULL, NULL, { 0 } };

static void
notify_ready (void)
{
    const char *p = g_getenv ("NOTIFY_SOCKET");
    struct sockaddr_un a = { .sun_family = AF_UNIX };
    if (!p || strlen (p) >= sizeof a.sun_path) return;
    memcpy (a.sun_path, p, strlen (p));
    if (*p == '@') a.sun_path[0] = 0;
    int fd = socket (AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return;
    if (sendto (fd, "READY=1", 7, 0, (struct sockaddr *) &a, offsetof (struct sockaddr_un, sun_path) + strlen (p)) < 0)
        g_warning ("sd_notify gagal");
    close (fd);
    g_unsetenv ("NOTIFY_SOCKET");
}

static void
on_bus (GDBusConnection *conn, const gchar *name, gpointer ud)
{
    GError *e = NULL;
    if (!g_dbus_connection_register_object (conn, FM1_PATH, ud, &VTABLE, NULL, NULL, &e)) {
        g_warning ("%s", e->message);
        g_error_free (e);
        status = 1;
        g_main_loop_quit (loop);
    }
}

static void
on_acquired (GDBusConnection *conn, const gchar *name, gpointer ud)
{
    g_message ("memegang %s", name);
    notify_ready ();
}

static void
on_lost (GDBusConnection *conn, const gchar *name, gpointer ud)
{
    if (!conn) {
        g_warning ("tidak ada session bus");
        status = 1;
        g_main_loop_quit (loop);
        return;
    }
    g_message ("%s sedang dipegang program lain, mengantre", name);
    notify_ready ();
}

static gboolean
on_term (gpointer ud)
{
    g_main_loop_quit (loop);
    return G_SOURCE_CONTINUE;
}

int
main (void)
{
    loop = g_main_loop_new (NULL, FALSE);
    GDBusNodeInfo *node = g_dbus_node_info_new_for_xml (XML, NULL);
    g_unix_signal_add (SIGTERM, on_term, NULL);
    g_unix_signal_add (SIGINT, on_term, NULL);
    guint id = g_bus_own_name (G_BUS_TYPE_SESSION, FM1, G_BUS_NAME_OWNER_FLAGS_NONE, on_bus, on_acquired, on_lost,
                               node->interfaces[0], NULL);
    g_main_loop_run (loop);
    g_bus_unown_name (id);
    g_dbus_node_info_unref (node);
    g_main_loop_unref (loop);
    return status;
}
