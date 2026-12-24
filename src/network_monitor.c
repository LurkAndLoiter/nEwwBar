/* nm-listener.c – lightweight event-driven NetworkManager D-Bus listener
 * Emits JSON for Wired + Wireless devices, APs (SSID/freq/strength/connected/known)
 * and known connection status. No polling after startup. Debounced + strength thresholds.
 *
 * Build: gcc -O2 -Wall -o nm-listener nm-listener.c $(pkg-config --cflags --libs gio-2.0)
 */

#include <gio/gio.h>
#include <glib.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define NM_SERVICE          "org.freedesktop.NetworkManager"
#define NM_PATH             "/org/freedesktop/NetworkManager"
#define NM_IFACE            "org.freedesktop.NetworkManager"
#define DEVICE_IFACE        "org.freedesktop.NetworkManager.Device"
#define WIFI_IFACE          "org.freedesktop.NetworkManager.Device.Wireless"
#define AP_IFACE            "org.freedesktop.NetworkManager.AccessPoint"
#define SETTINGS_IFACE      "org.freedesktop.NetworkManager.Settings"
#define SETTINGS_PATH       "/org/freedesktop/NetworkManager/Settings"
#define CONN_IFACE          "org.freedesktop.NetworkManager.Settings.Connection"
#define PROPS_IFACE         "org.freedesktop.DBus.Properties"
#define ACTIVE_IFACE        "org.freedesktop.NetworkManager.Connection.Active"

#define NM_DEVICE_TYPE_ETHERNET  1
#define NM_DEVICE_TYPE_WIFI      2

#define DEBOUNCE_MS  150

/* Strength thresholds – only emit when the active AP crosses one of these */
static const guint8 STRENGTH_THRESHOLDS[] = { 20, 35, 50, 70 };
#define N_THRESHOLDS (G_N_ELEMENTS(STRENGTH_THRESHOLDS))

static GDBusConnection *bus;
static GMainLoop *loop;
static guint debounce_id = 0;
static GHashTable *known_ssids;
static GHashTable *active_aps;

/* ---------- helpers ---------- */

static gchar *ssid_from_ay(GVariant *ay)
{
    gsize len = 0;
    const guint8 *data = g_variant_get_fixed_array(ay, &len, 1);
    if (!data || len == 0)
        return g_strdup("");
    return g_strndup((const char *)data, len);
}

static GVariant *props_get(const char *path, const char *iface, const char *prop)
/* nm-listener.c – lightweight event-driven NetworkManager D-Bus listener
 * Emits JSON for Wired + Wireless devices, APs (SSID/freq/strength/connected/known)
 * and known connection status. No polling after startup. Debounced + strength thresholds.
 *
 * Build: gcc -O2 -Wall -o nm-listener nm-listener.c $(pkg-config --cflags --libs gio-2.0)
 */
{
    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_sync(
        bus, NM_SERVICE, path, PROPS_IFACE, "Get",
        g_variant_new("(ss)", iface, prop),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, &err);
    if (err) {
        g_clear_error(&err);
        return NULL;
    }
    GVariant *v = NULL;
    g_variant_get(ret, "(v)", &v);
    g_variant_unref(ret);
    return v;
}

/* Return the “level” index for a strength value (0 = weakest … N_THRESHOLDS = strongest) */
static int strength_level(guint8 s)
{
    int i;
    for (i = 0; i < N_THRESHOLDS; i++) {
        if (s < STRENGTH_THRESHOLDS[i])
            return i;
    }
    return N_THRESHOLDS;
}

static void refresh_known_ssids(void)
{
    g_hash_table_remove_all(known_ssids);

    GError *err = NULL;
    GVariant *ret = g_dbus_connection_call_sync(
        bus, NM_SERVICE, SETTINGS_PATH, SETTINGS_IFACE, "ListConnections",
        NULL, G_VARIANT_TYPE("(ao)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, &err);
    if (err) {
        g_clear_error(&err);
        return;
    }

    GVariantIter *iter;
    const char *cpath;
    g_variant_get(ret, "(ao)", &iter);
    while (g_variant_iter_next(iter, "o", &cpath)) {
        GVariant *settings = g_dbus_connection_call_sync(
            bus, NM_SERVICE, cpath, CONN_IFACE, "GetSettings",
            NULL, G_VARIANT_TYPE("(a{sa{sv}})"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL);
        if (!settings)
            continue;

        GVariant *dict = NULL;
        g_variant_get(settings, "(@a{sa{sv}})", &dict);

        GVariant *wifi = g_variant_lookup_value(dict, "802-11-wireless", G_VARIANT_TYPE("a{sv}"));
        if (wifi) {
            GVariant *ssid_v = g_variant_lookup_value(wifi, "ssid", G_VARIANT_TYPE("ay"));
            if (ssid_v) {
                gchar *ssid = ssid_from_ay(ssid_v);
                if (ssid[0])
                    g_hash_table_insert(known_ssids, ssid, GINT_TO_POINTER(1));
                else
                    g_free(ssid);
                g_variant_unref(ssid_v);
            }
            g_variant_unref(wifi);
        }
        g_variant_unref(dict);
        g_variant_unref(settings);
    }
    g_variant_iter_free(iter);
    g_variant_unref(ret);
}

/* ---------- JSON emission ---------- */

static void append_json_string(GString *s, const char *str)
{
    g_string_append_c(s, '"');
    for (const char *p = str; *p; p++) {
        switch (*p) {
        case '"':  g_string_append(s, "\\\""); break;
        case '\\': g_string_append(s, "\\\\"); break;
        case '\n': g_string_append(s, "\\n");  break;
        case '\r': g_string_append(s, "\\r");  break;
        case '\t': g_string_append(s, "\\t");  break;
        default:
            if ((unsigned char)*p < 0x20)
                g_string_append_printf(s, "\\u%04x", (unsigned char)*p);
            else
                g_string_append_c(s, *p);
        }
    }
    g_string_append_c(s, '"');
}

static void emit_json(void)
{
    /* Rebuild the active-AP → last-strength map */
    GHashTable *new_active = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    GString *js = g_string_sized_new(4096);
    g_string_append_c(js, '[');

    GError *err = NULL;
    GVariant *devs = g_dbus_connection_call_sync(
        bus, NM_SERVICE, NM_PATH, NM_IFACE, "GetDevices",
        NULL, G_VARIANT_TYPE("(ao)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, &err);
    if (err) {
        g_printerr("GetDevices failed: %s\n", err->message);
        g_clear_error(&err);
        g_string_free(js, TRUE);
        g_hash_table_destroy(new_active);
        return;
    }

    GVariantIter *iter;
    const char *dpath;
    gboolean first_dev = TRUE;
    g_variant_get(devs, "(ao)", &iter);

    while (g_variant_iter_next(iter, "o", &dpath)) {
        GVariant *type_v = props_get(dpath, DEVICE_IFACE, "DeviceType");
        if (!type_v)
            continue;
        guint32 dtype = g_variant_get_uint32(type_v);
        g_variant_unref(type_v);
        if (dtype != NM_DEVICE_TYPE_ETHERNET && dtype != NM_DEVICE_TYPE_WIFI)
            continue;

        GVariant *iface_v = props_get(dpath, DEVICE_IFACE, "Interface");
        GVariant *state_v = props_get(dpath, DEVICE_IFACE, "State");
        if (!iface_v || !state_v) {
            g_clear_pointer(&iface_v, g_variant_unref);
            g_clear_pointer(&state_v, g_variant_unref);
            continue;
        }
        const char *iface = g_variant_get_string(iface_v, NULL);
        guint32 state = g_variant_get_uint32(state_v);

        if (!first_dev)
            g_string_append_c(js, ',');
        first_dev = FALSE;

        g_string_append(js, "{\"interface\":");
        append_json_string(js, iface);
        g_string_append_printf(js, ",\"type\":\"%s\",\"state\":%u,\"connections\":[",
                               dtype == NM_DEVICE_TYPE_WIFI ? "Wireless" : "Wired",
                               state);

        if (dtype == NM_DEVICE_TYPE_WIFI) {
            GVariant *active_v = props_get(dpath, WIFI_IFACE, "ActiveAccessPoint");
            const char *active_path = "/";
            if (active_v) {
                active_path = g_variant_get_string(active_v, NULL);
            }

            GVariant *aps = g_dbus_connection_call_sync(
                bus, NM_SERVICE, dpath, WIFI_IFACE, "GetAllAccessPoints",
                NULL, G_VARIANT_TYPE("(ao)"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
            if (!aps)
                aps = props_get(dpath, WIFI_IFACE, "AccessPoints");

            if (aps) {
                GVariantIter *ap_iter;
                const char *ap_path;
                gboolean first_ap = TRUE;

                if (g_variant_is_of_type(aps, G_VARIANT_TYPE("(ao)")))
                    g_variant_get(aps, "(ao)", &ap_iter);
                else
                    g_variant_get(aps, "ao", &ap_iter);

                while (g_variant_iter_next(ap_iter, "o", &ap_path)) {
                    GVariant *ssid_v = props_get(ap_path, AP_IFACE, "Ssid");
                    GVariant *freq_v = props_get(ap_path, AP_IFACE, "Frequency");
                    GVariant *str_v  = props_get(ap_path, AP_IFACE, "Strength");
                    GVariant *uuid_v  = props_get(ap_path, AP_IFACE, "HwAddress");
                    GVariant *rsn_v = props_get(ap_path, AP_IFACE, "RsnFlags");
                    GVariant *wpa_v = props_get(ap_path, AP_IFACE, "WpaFlags");
                    if (!ssid_v) {
                        g_clear_pointer(&freq_v, g_variant_unref);
                        g_clear_pointer(&str_v, g_variant_unref);
                        g_clear_pointer(&uuid_v, g_variant_unref);
                        g_clear_pointer(&rsn_v, g_variant_unref);
                        g_clear_pointer(&wpa_v, g_variant_unref);
                        continue;
                    }
                    gchar *ssid = ssid_from_ay(ssid_v);
                    guint32 freq = freq_v ? g_variant_get_uint32(freq_v) : 0;
                    guint8 strength = str_v ? g_variant_get_byte(str_v) : 0;
                    const gchar *uuid = g_variant_get_string(uuid_v, NULL);
                    gboolean connected = (strcmp(ap_path, active_path) == 0);
                    gboolean known = g_hash_table_contains(known_ssids, ssid);
                    gboolean secured =
                      (rsn_v ? g_variant_get_uint32(rsn_v) : 0) != 0 ||
                      (wpa_v ? g_variant_get_uint32(wpa_v) : 0) != 0;

                    if (connected && strcmp(active_path, "/") != 0) {
                        g_hash_table_insert(new_active, g_strdup(ap_path),
                                            GUINT_TO_POINTER((guint)strength));
                    }

                    if (!first_ap)
                        g_string_append_c(js, ',');
                    first_ap = FALSE;
                    g_string_append(js, "{\"id\":");
                    append_json_string(js, ssid);
                    g_string_append(js, ",\"uuid\":");
                    append_json_string(js, uuid);
                    g_string_append_printf(js,
                        ",\"frequency\":%u,\"strength\":%u,\"connected\":%s,\"known\":%s,\"secured\":%s}",
                        freq, strength,
                        connected ? "true" : "false",
                        known ? "true" : "false",
                        secured ? "true" : "false");

                    g_free(ssid);
                    g_variant_unref(ssid_v);
                    g_variant_unref(uuid_v);
                    g_clear_pointer(&freq_v, g_variant_unref);
                    g_clear_pointer(&str_v, g_variant_unref);
                    g_clear_pointer(&rsn_v, g_variant_unref);
                    g_clear_pointer(&wpa_v, g_variant_unref);
                }
                g_variant_iter_free(ap_iter);
                g_variant_unref(aps);
            }
            g_clear_pointer(&active_v, g_variant_unref);
        } else {
            const char *active_settings_path = NULL;
            GVariant *active_conn_v = props_get(dpath, DEVICE_IFACE, "ActiveConnection");
            if (active_conn_v) {
                const char *active_obj = g_variant_get_string(active_conn_v, NULL);
                if (active_obj && strcmp(active_obj, "/") != 0) {
                    GVariant *conn_v = props_get(active_obj, ACTIVE_IFACE, "Connection");
                    if (conn_v) {
                        active_settings_path = g_variant_get_string(conn_v, NULL);
                    }
                    g_clear_pointer(&conn_v, g_variant_unref);
                }
            }

            GVariant *avail = props_get(dpath, DEVICE_IFACE, "AvailableConnections");
            if (avail) {
                GVariantIter *c_iter;
                const char *cpath;
                gboolean first_c = TRUE;
                g_variant_get(avail, "ao", &c_iter);
                while (g_variant_iter_next(c_iter, "o", &cpath)) {
                    GVariant *settings = g_dbus_connection_call_sync(
                        bus, NM_SERVICE, cpath, CONN_IFACE, "GetSettings",
                        NULL, G_VARIANT_TYPE("(a{sa{sv}})"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL);
                    const char *id = "unknown";
                    gchar *id_owned = NULL;
                    if (settings) {
                        GVariant *dict = NULL;
                        g_variant_get(settings, "(@a{sa{sv}})", &dict);
                        GVariant *conn = g_variant_lookup_value(dict, "connection", G_VARIANT_TYPE("a{sv}"));
                        if (conn) {
                            GVariant *id_v = g_variant_lookup_value(conn, "id", G_VARIANT_TYPE_STRING);
                            if (id_v) {
                                id = g_variant_get_string(id_v, NULL);
                                id_owned = g_strdup(id);
                                g_variant_unref(id_v);
                            }
                            g_variant_unref(conn);
                        }
                        g_variant_unref(dict);
                        g_variant_unref(settings);
                    }

                    gboolean connected = (active_settings_path &&
                                          strcmp(cpath, active_settings_path) == 0);
                    if (!first_c)
                        g_string_append_c(js, ',');
                    first_c = FALSE;
                    g_string_append(js, "{\"id\":");
                    append_json_string(js, id_owned ? id_owned : id);
                    g_string_append_printf(js, ",\"connected\":%s}",
                                           connected ? "true" : "false");
                    g_free(id_owned);
                }
                g_variant_iter_free(c_iter);
                g_variant_unref(avail);
            }
            g_clear_pointer(&active_conn_v, g_variant_unref);
        }

        g_string_append(js, "]}");
        g_variant_unref(iface_v);
        g_variant_unref(state_v);
    }
    g_variant_iter_free(iter);
    g_variant_unref(devs);

    g_string_append(js, "]\n");
    fputs(js->str, stdout);
    fflush(stdout);
    g_string_free(js, TRUE);

    /* Swap in the new active-AP map */
    g_hash_table_destroy(active_aps);
    active_aps = new_active;
}

/* ---------- debounce ---------- */

static gboolean debounce_cb(gpointer data)
{
    debounce_id = 0;
    emit_json();
    return G_SOURCE_REMOVE;
}

static void schedule_emit(void)
{
    if (debounce_id)
        g_source_remove(debounce_id);
    debounce_id = g_timeout_add(DEBOUNCE_MS, debounce_cb, NULL);
}

/* ---------- signal handlers ---------- */

static void on_signal(GDBusConnection *conn,
                      const gchar *sender,
                      const gchar *object_path,
                      const gchar *interface_name,
                      const gchar *signal_name,
                      GVariant *parameters,
                      gpointer user_data)
{
    gboolean is_ap_path = g_str_has_prefix(object_path,
                            "/org/freedesktop/NetworkManager/AccessPoint/");

    /* ------------------------------------------------------------------ */
    /* 1. Fast path: no active wireless connection at all                 */
    /*    → completely ignore every AccessPoint signal (Strength noise)   */
    /* ------------------------------------------------------------------ */
    if (is_ap_path && g_hash_table_size(active_aps) == 0)
        return;

    /* ------------------------------------------------------------------ */
    /* 2. Strength updates – only for currently active APs + thresholds   */
    /* ------------------------------------------------------------------ */
    if (is_ap_path &&
        (g_strcmp0(interface_name, AP_IFACE) == 0 ||
         g_strcmp0(interface_name, PROPS_IFACE) == 0) &&
        g_strcmp0(signal_name, "PropertiesChanged") == 0) {

        /* Must be one of the currently active APs */
        if (!g_hash_table_contains(active_aps, object_path))
            return;

        /* Correct standard PropertiesChanged signature:
         *   (s interface_name, a{sv} changed_properties, as invalidated)
         */
        const char *prop_iface = NULL;
        GVariant *changed = NULL;
        GVariant *invalidated = NULL;

        if (g_variant_is_of_type(parameters, G_VARIANT_TYPE("(sa{sv}as)"))) {
            g_variant_get(parameters, "(&s@a{sv}@as)",
                          &prop_iface, &changed, &invalidated);
        } else if (g_variant_is_of_type(parameters, G_VARIANT_TYPE("(a{sv})"))) {
            /* legacy NM-style PropertiesChanged */
            g_variant_get(parameters, "(@a{sv})", &changed);
        } else {
            return;   /* unknown shape */
        }

        if (!changed) {
            g_clear_pointer(&invalidated, g_variant_unref);
            return;
        }

        GVariant *str_v = g_variant_lookup_value(changed, "Strength",
                                                 G_VARIANT_TYPE_BYTE);
        if (!str_v) {
            /* Some other property on the active AP changed → still interesting */
            g_variant_unref(changed);
            g_clear_pointer(&invalidated, g_variant_unref);
            schedule_emit();
            return;
        }

        guint8 new_strength = g_variant_get_byte(str_v);
        g_variant_unref(str_v);
        g_variant_unref(changed);
        g_clear_pointer(&invalidated, g_variant_unref);

        guint last = GPOINTER_TO_UINT(g_hash_table_lookup(active_aps, object_path));
        int old_level = strength_level((guint8)last);
        int new_level = strength_level(new_strength);

        if (old_level == new_level)
            return;   /* same threshold bucket → ignore */

        /* Level crossed → update cache and schedule */
        g_hash_table_insert(active_aps, g_strdup(object_path),
                            GUINT_TO_POINTER((guint)new_strength));
        schedule_emit();
        return;
    }

    /* ------------------------------------------------------------------ */
    /* 3. Everything else that is interesting                             */
    /* ------------------------------------------------------------------ */
    if (g_str_has_prefix(object_path, "/org/freedesktop/NetworkManager/Devices/") ||
        is_ap_path ||
        g_strcmp0(object_path, NM_PATH) == 0 ||
        g_strcmp0(object_path, SETTINGS_PATH) == 0 ||
        g_str_has_prefix(object_path, "/org/freedesktop/NetworkManager/Settings/")) {

        if (g_strcmp0(interface_name, SETTINGS_IFACE) == 0 ||
            g_str_has_prefix(object_path, "/org/freedesktop/NetworkManager/Settings/")) {
            refresh_known_ssids();
        }
        schedule_emit();
    }
}

/* ---------- main ---------- */

int main(int argc, char **argv)
{
    GError *err = NULL;

    bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &err);
    if (!bus) {
        g_printerr("Cannot connect to system bus: %s\n", err->message);
        return 1;
    }

    known_ssids = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    active_aps  = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    g_dbus_connection_signal_subscribe(bus, NM_SERVICE, NULL, NULL, NULL, NULL,
                                       G_DBUS_SIGNAL_FLAGS_NONE,
                                       on_signal, NULL, NULL);

    refresh_known_ssids();
    emit_json();   /* populates active_aps with current strengths */

    loop = g_main_loop_new(NULL, FALSE);
    g_main_loop_run(loop);

    g_hash_table_destroy(known_ssids);
    g_hash_table_destroy(active_aps);
    g_object_unref(bus);
    g_main_loop_unref(loop);
    return 0;
}
