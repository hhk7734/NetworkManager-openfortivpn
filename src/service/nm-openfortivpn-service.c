/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "config.h"

#ifdef OPENFORTIVPN_TEST_PATH
#undef OPENFORTIVPN_PATH
#define OPENFORTIVPN_PATH OPENFORTIVPN_TEST_PATH
#endif

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <gio/gio.h>
#include <glib-unix.h>
#include <NetworkManager.h>

#include "nm-openfortivpn-service.h"
#include "nm-openfortivpn-service-defines.h"
#include "utils.h"

#define CHILD_KILL_TIMEOUT_SEC 5

#ifndef RETRY_DELAY_MIN_SEC
#define RETRY_DELAY_MIN_SEC 5
#endif
#define RETRY_DELAY_MAX_SEC 60

#ifndef RETRY_ATTEMPTS_MAX
#define RETRY_ATTEMPTS_MAX 10
#endif

struct _NMOpenfortivpnPlugin {
    NMVpnServicePlugin parent;

    GSubprocess  *child;
    GCancellable *cancellable;
    GDataInputStream *child_stdout;
    gboolean      stopping;
    guint         kill_timeout_id;
    gboolean      failing;
    NMVpnPluginFailure failure;
    gboolean      awaiting_retry;
    gboolean      spawn_pending;

    char        **argv;
    char         *password;
    gboolean      tunnel_up;
    guint         retry_id;
    guint         retry_delay;
    guint         retry_attempts;
    char         *gateway;
    char         *tundev;

    char         *local_addr;
    char        **dns_list;
};

G_DEFINE_TYPE(NMOpenfortivpnPlugin, nm_openfortivpn_plugin, NM_TYPE_VPN_SERVICE_PLUGIN)

enum { SIGNAL_CHILD_EXITED, N_SIGNALS };
static guint signals[N_SIGNALS];

static void
openfortivpn_fail(NMOpenfortivpnPlugin *self, NMVpnPluginFailure reason, const char *fmt, ...)
{
    g_autofree char *msg = NULL;
    va_list ap;

    va_start(ap, fmt);
    msg = g_strdup_vprintf(fmt, ap);
    va_end(ap);

    g_warning("%s", msg);
    self->failing = TRUE;
    self->failure = reason;
    nm_vpn_service_plugin_disconnect(NM_VPN_SERVICE_PLUGIN(self), NULL);
}

static gboolean
is_login_rejection(const char *line)
{
    return strstr(line, "Could not authenticate") ||
           strstr(line, "authentication failed") ||
           strstr(line, "No OTP specified") ||
           strstr(line, "No token specified");
}

static char **
build_openfortivpn_argv(NMSettingVpn *s_vpn, GError **error)
{
    const char *gateway = nm_setting_vpn_get_data_item(s_vpn, NM_OPENFORTIVPN_KEY_GATEWAY);
    const char *port    = nm_setting_vpn_get_data_item(s_vpn, NM_OPENFORTIVPN_KEY_PORT);
    const char *user    = nm_setting_vpn_get_data_item(s_vpn, NM_OPENFORTIVPN_KEY_USER);
    const char *trusted = nm_setting_vpn_get_data_item(s_vpn, NM_OPENFORTIVPN_KEY_TRUSTED_CERT);
    const char *no_dtls = nm_setting_vpn_get_data_item(s_vpn, NM_OPENFORTIVPN_KEY_NO_DTLS);
    const char *insecure = nm_setting_vpn_get_data_item(s_vpn, NM_OPENFORTIVPN_KEY_INSECURE_SSL);

    if (!gateway || !*gateway) {
        g_set_error_literal(error, NM_VPN_PLUGIN_ERROR,
                            NM_VPN_PLUGIN_ERROR_BAD_ARGUMENTS,
                            "missing required '" NM_OPENFORTIVPN_KEY_GATEWAY "'");
        return NULL;
    }
    if (!user || !*user) {
        g_set_error_literal(error, NM_VPN_PLUGIN_ERROR,
                            NM_VPN_PLUGIN_ERROR_BAD_ARGUMENTS,
                            "missing required '" NM_OPENFORTIVPN_KEY_USER "'");
        return NULL;
    }

    g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
    g_ptr_array_add(argv, g_strdup(OPENFORTIVPN_PATH));

    if (port && *port)
        g_ptr_array_add(argv, g_strdup_printf("%s:%s", gateway, port));
    else
        g_ptr_array_add(argv, g_strdup(gateway));

    g_ptr_array_add(argv, g_strdup("--username"));
    g_ptr_array_add(argv, g_strdup(user));

    g_ptr_array_add(argv, g_strdup("--pppd-log=/dev/null"));
    g_ptr_array_add(argv, g_strdup("--persistent=0"));

    if (trusted && *trusted) {
        g_ptr_array_add(argv, g_strdup("--trusted-cert"));
        g_ptr_array_add(argv, g_strdup(trusted));
    }
    if (nm_openfortivpn_str_is_yes(no_dtls))
        g_ptr_array_add(argv, g_strdup("--no-dtls"));
    if (nm_openfortivpn_str_is_yes(insecure))
        g_ptr_array_add(argv, g_strdup("--insecure-ssl"));

    g_ptr_array_add(argv, NULL);
    return (char **) g_ptr_array_steal(argv, NULL);
}

static void
parse_got_addresses(NMOpenfortivpnPlugin *self, const char *line)
{
    const char *p = strstr(line, "Got addresses: [");
    if (!p) return;
    p += strlen("Got addresses: [");
    const char *end = strchr(p, ']');
    if (!end) return;

    g_clear_pointer(&self->local_addr, g_free);
    self->local_addr = g_strndup(p, end - p);

    p = strstr(end, "ns [");
    if (!p) return;
    p += 4;
    end = strchr(p, ']');
    if (!end) return;

    g_autofree char *ns = g_strndup(p, end - p);
    g_strfreev(self->dns_list);
    self->dns_list = g_strsplit(ns, ", ", 0);
}

static void
parse_interface_up(NMOpenfortivpnPlugin *self, const char *line)
{
    const char *p = strstr(line, "Interface ");
    if (!p) return;
    p += strlen("Interface ");
    const char *end = strstr(p, " is UP");
    if (!end || end == p) return;

    g_clear_pointer(&self->tundev, g_free);
    self->tundev = g_strndup(p, end - p);
}

static guint32
resolve_gateway(NMOpenfortivpnPlugin *self)
{
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo *res = NULL;
    guint32 addr;

    if (!self->gateway || !*self->gateway)
        return 0;
    if (getaddrinfo(self->gateway, NULL, &hints, &res) != 0 || !res) {
        g_warning("openfortivpn: could not resolve gateway '%s'", self->gateway);
        return 0;
    }
    addr = ((struct sockaddr_in *) res->ai_addr)->sin_addr.s_addr;
    freeaddrinfo(res);
    return addr;
}

static void
publish_config(NMOpenfortivpnPlugin *self)
{
    GVariantBuilder b;
    struct in_addr in;
    guint32 gateway_addr;

    g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);

    if (!self->tundev)
        g_warning("openfortivpn: tunnel device wasn't parsed; assuming ppp0");
    g_variant_builder_add(&b, "{sv}",
                          NM_VPN_PLUGIN_CONFIG_TUNDEV,
                          g_variant_new_string(self->tundev ? self->tundev : "ppp0"));
    g_variant_builder_add(&b, "{sv}",
                          NM_VPN_PLUGIN_CONFIG_HAS_IP4, g_variant_new_boolean(TRUE));

    gateway_addr = resolve_gateway(self);
    if (gateway_addr)
        g_variant_builder_add(&b, "{sv}",
                              NM_VPN_PLUGIN_CONFIG_EXT_GATEWAY,
                              g_variant_new_uint32(gateway_addr));

    nm_vpn_service_plugin_set_config(NM_VPN_SERVICE_PLUGIN(self),
                                     g_variant_builder_end(&b));

    g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);

    if (self->local_addr && inet_pton(AF_INET, self->local_addr, &in) == 1) {
        g_variant_builder_add(&b, "{sv}",
                              NM_VPN_PLUGIN_IP4_CONFIG_ADDRESS,
                              g_variant_new_uint32(in.s_addr));
        g_variant_builder_add(&b, "{sv}",
                              NM_VPN_PLUGIN_IP4_CONFIG_PREFIX,
                              g_variant_new_uint32(32));
    } else {
        g_warning("openfortivpn: tunnel is up but local IP wasn't parsed; "
                  "NM may reject the activation");
    }

    if (self->dns_list && self->dns_list[0]) {
        GVariantBuilder dns_b;
        g_variant_builder_init(&dns_b, G_VARIANT_TYPE("au"));
        for (gsize i = 0; self->dns_list[i]; i++) {
            struct in_addr dns_in;
            if (inet_pton(AF_INET, self->dns_list[i], &dns_in) == 1)
                g_variant_builder_add(&dns_b, "u", dns_in.s_addr);
        }
        g_variant_builder_add(&b, "{sv}",
                              NM_VPN_PLUGIN_IP4_CONFIG_DNS,
                              g_variant_builder_end(&dns_b));
    }

    g_variant_builder_add(&b, "{sv}",
                          NM_VPN_PLUGIN_IP4_CONFIG_NEVER_DEFAULT,
                          g_variant_new_boolean(TRUE));

    nm_vpn_service_plugin_set_ip4_config(NM_VPN_SERVICE_PLUGIN(self),
                                        g_variant_builder_end(&b));
}

static void forget_session(NMOpenfortivpnPlugin *self);

static void
on_tunnel_up(NMOpenfortivpnPlugin *self)
{
    self->tunnel_up = TRUE;
    forget_session(self);
    publish_config(self);
}

static void
on_tunnel_lost(NMOpenfortivpnPlugin *self)
{
    if (!self->tunnel_up)
        return;

    self->tunnel_up = FALSE;
    self->awaiting_retry = TRUE;
    openfortivpn_fail(self, NM_VPN_PLUGIN_FAILURE_CONNECT_FAILED,
                      "openfortivpn: tunnel lost");
}

static void child_read_line_async(NMOpenfortivpnPlugin *self, GDataInputStream *stream);

static void
on_child_line(GObject *src, GAsyncResult *res, gpointer user_data)
{
    NMOpenfortivpnPlugin *self = NM_OPENFORTIVPN_PLUGIN(user_data);
    GDataInputStream *stream = G_DATA_INPUT_STREAM(src);
    g_autoptr(GError) error = NULL;
    gsize len = 0;
    g_autofree char *line =
        g_data_input_stream_read_line_finish_utf8(stream, res, &len, &error);

    if (g_cancellable_is_cancelled(self->cancellable))
        return;

    if (error) {
        if (stream == self->child_stdout && !self->stopping)
            openfortivpn_fail(self, NM_VPN_PLUGIN_FAILURE_CONNECT_FAILED,
                              "openfortivpn read error: %s", error->message);
        return;
    }
    if (!line) {
        return;
    }

    fprintf(stderr, "openfortivpn: %s\n", line);
    fflush(stderr);

    if (self->stopping || stream != self->child_stdout) {
        child_read_line_async(self, stream);
        return;
    }

    if (strstr(line, "Got addresses: [")) {
        parse_got_addresses(self, line);
    } else if (strstr(line, "Interface ") && strstr(line, " is UP")) {
        parse_interface_up(self, line);
    } else if (strstr(line, "Tunnel is up and running")) {
        on_tunnel_up(self);
    } else if (strstr(line, "Terminated pppd")) {
        on_tunnel_lost(self);
    } else if (!self->tunnel_up && is_login_rejection(line)) {
        openfortivpn_fail(self, NM_VPN_PLUGIN_FAILURE_LOGIN_FAILED,
                          "openfortivpn: gateway rejected the login: %s", line);
    }

    child_read_line_async(self, stream);
}

static void
child_read_line_async(NMOpenfortivpnPlugin *self, GDataInputStream *stream)
{
    g_data_input_stream_read_line_async(stream,
                                        G_PRIORITY_DEFAULT,
                                        self->cancellable,
                                        on_child_line,
                                        self);
}

static gboolean spawn_openfortivpn(NMOpenfortivpnPlugin *self, char **argv, GError **error);
static void schedule_retry(NMOpenfortivpnPlugin *self);

static void
on_child_exited(GObject *src, GAsyncResult *res, gpointer user_data)
{
    g_autoptr(NMOpenfortivpnPlugin) self = NM_OPENFORTIVPN_PLUGIN(user_data);
    g_autoptr(GError) error = NULL;
    gboolean ok = g_subprocess_wait_check_finish(G_SUBPROCESS(src), res, &error);

    g_clear_handle_id(&self->kill_timeout_id, g_source_remove);
    g_clear_object(&self->child);

    if (self->spawn_pending) {
        g_autoptr(GError) spawn_error = NULL;

        self->spawn_pending = FALSE;
        if (!spawn_openfortivpn(self, self->argv, &spawn_error))
            openfortivpn_fail(self, NM_VPN_PLUGIN_FAILURE_CONNECT_FAILED,
                              "openfortivpn: could not start: %s", spawn_error->message);
    } else if (self->stopping) {
    } else if (self->tunnel_up) {
        on_tunnel_lost(self);
    } else if (!ok) {
        g_message("openfortivpn exited: %s", error->message);
        schedule_retry(self);
    } else {
        nm_vpn_service_plugin_disconnect(NM_VPN_SERVICE_PLUGIN(self), NULL);
    }

    g_signal_emit(self, signals[SIGNAL_CHILD_EXITED], 0);
}

static gboolean
on_retry(gpointer user_data)
{
    NMOpenfortivpnPlugin *self = NM_OPENFORTIVPN_PLUGIN(user_data);
    g_autoptr(GError) error = NULL;

    self->retry_id = 0;
    if (!spawn_openfortivpn(self, self->argv, &error)) {
        g_warning("openfortivpn: could not restart: %s", error->message);
        schedule_retry(self);
    }
    return G_SOURCE_REMOVE;
}

static void
schedule_retry(NMOpenfortivpnPlugin *self)
{
    guint delay = self->retry_delay;

    if (self->retry_attempts >= RETRY_ATTEMPTS_MAX) {
        openfortivpn_fail(self, NM_VPN_PLUGIN_FAILURE_CONNECT_FAILED,
                          "openfortivpn: tunnel not up after %u retries; giving up",
                          self->retry_attempts);
        return;
    }
    self->retry_attempts++;
    g_message("openfortivpn: retrying in %u s", delay);
    self->retry_delay = MIN(delay * 2, RETRY_DELAY_MAX_SEC);
    self->retry_id = g_timeout_add_seconds(delay, on_retry, self);
}

static gboolean
on_kill_timeout(gpointer user_data)
{
    NMOpenfortivpnPlugin *self = NM_OPENFORTIVPN_PLUGIN(user_data);

    self->kill_timeout_id = 0;
    if (self->child) {
        g_warning("openfortivpn didn't exit %d s after SIGINT; killing it",
                  CHILD_KILL_TIMEOUT_SEC);
        g_subprocess_force_exit(self->child);
    }
    return G_SOURCE_REMOVE;
}

static void
forget_session(NMOpenfortivpnPlugin *self)
{
    if (self->password) {
        explicit_bzero(self->password, strlen(self->password));
        g_clear_pointer(&self->password, g_free);
    }
    g_clear_pointer(&self->argv, g_strfreev);
}

static void
stop_child(NMOpenfortivpnPlugin *self)
{
    if (self->stopping)
        return;

    self->stopping = TRUE;
    self->spawn_pending = FALSE;
    g_clear_handle_id(&self->retry_id, g_source_remove);
    forget_session(self);
    if (!self->child)
        return;

    g_subprocess_send_signal(self->child, SIGINT);
    g_clear_handle_id(&self->kill_timeout_id, g_source_remove);
    self->kill_timeout_id = g_timeout_add_seconds(CHILD_KILL_TIMEOUT_SEC,
                                                  on_kill_timeout, self);
}

gboolean
nm_openfortivpn_plugin_awaits_retry(NMOpenfortivpnPlugin *self)
{
    return self->awaiting_retry;
}

gboolean
nm_openfortivpn_plugin_has_child(NMOpenfortivpnPlugin *self)
{
    return self->child != NULL;
}

static gboolean
spawn_openfortivpn(NMOpenfortivpnPlugin *self, char **argv, GError **error)
{
    g_autoptr(GSubprocessLauncher) l =
        g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDIN_PIPE |
                                  G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                  G_SUBPROCESS_FLAGS_STDERR_MERGE);

    self->tunnel_up = FALSE;
    g_clear_pointer(&self->tundev,     g_free);
    g_clear_pointer(&self->local_addr, g_free);
    g_clear_pointer(&self->dns_list,   g_strfreev);

    fprintf(stderr, "nm-openfortivpn-service: spawning:");
    for (int i = 0; argv[i]; i++) fprintf(stderr, " %s", argv[i]);
    fputc('\n', stderr);
    fflush(stderr);

    self->child = g_subprocess_launcher_spawnv(l, (const char *const *) argv, error);
    if (!self->child) {
        fprintf(stderr, "nm-openfortivpn-service: spawnv failed: %s\n",
                error && *error ? (*error)->message : "(no error)");
        fflush(stderr);
        return FALSE;
    }
    fprintf(stderr, "nm-openfortivpn-service: openfortivpn started, pid=%s\n",
            g_subprocess_get_identifier(self->child));
    fflush(stderr);

    GOutputStream *child_stdin = g_subprocess_get_stdin_pipe(self->child);
    if (child_stdin && self->password) {
        g_autofree char *pw_line = g_strdup_printf("%s\n", self->password);
        g_output_stream_write_all(child_stdin, pw_line, strlen(pw_line),
                                  NULL, NULL, NULL);
        explicit_bzero(pw_line, strlen(pw_line));
        g_output_stream_close(child_stdin, NULL, NULL);
    }

    GInputStream *child_out = g_subprocess_get_stdout_pipe(self->child);
    g_clear_object(&self->child_stdout);
    self->child_stdout = g_data_input_stream_new(child_out);
    child_read_line_async(self, self->child_stdout);

    g_subprocess_wait_check_async(self->child,
                                  NULL,
                                  on_child_exited,
                                  g_object_ref(self));
    return TRUE;
}

static gboolean
openfortivpn_connect(NMVpnServicePlugin *plugin, NMConnection *connection, GError **error)
{
    NMOpenfortivpnPlugin *self = NM_OPENFORTIVPN_PLUGIN(plugin);
    NMSettingVpn *s_vpn = nm_connection_get_setting_vpn(connection);
    if (!s_vpn) {
        g_set_error_literal(error, NM_VPN_PLUGIN_ERROR,
                            NM_VPN_PLUGIN_ERROR_BAD_ARGUMENTS,
                            "connection has no VPN setting");
        return FALSE;
    }

    g_clear_pointer(&self->gateway, g_free);
    self->gateway = g_strdup(nm_setting_vpn_get_data_item(s_vpn, NM_OPENFORTIVPN_KEY_GATEWAY));

    g_auto(GStrv) argv = build_openfortivpn_argv(s_vpn, error);
    if (!argv)
        return FALSE;

    const char *password = nm_setting_vpn_get_secret(s_vpn, NM_OPENFORTIVPN_KEY_PASSWORD);
    if (!password) {
        g_set_error_literal(error, NM_VPN_PLUGIN_ERROR,
                            NM_VPN_PLUGIN_ERROR_BAD_ARGUMENTS,
                            "no password supplied");
        return FALSE;
    }

    g_clear_object(&self->cancellable);
    self->cancellable = g_cancellable_new();

    forget_session(self);
    self->argv = g_steal_pointer(&argv);
    self->password = g_strdup(password);
    self->stopping = FALSE;
    self->failing = FALSE;
    self->awaiting_retry = FALSE;
    self->retry_delay = RETRY_DELAY_MIN_SEC;
    self->retry_attempts = 0;

    if (self->child) {
        self->spawn_pending = TRUE;
        g_clear_object(&self->child_stdout);
        return TRUE;
    }

    if (!spawn_openfortivpn(self, self->argv, error)) {
        forget_session(self);
        return FALSE;
    }

    return TRUE;
}

static gboolean
openfortivpn_need_secrets(G_GNUC_UNUSED NMVpnServicePlugin *plugin,
                     NMConnection *connection,
                     const char **setting_name,
                     G_GNUC_UNUSED GError **error)
{
    NMSettingVpn *s_vpn = nm_connection_get_setting_vpn(connection);
    if (!s_vpn ||
        !nm_setting_vpn_get_secret(s_vpn, NM_OPENFORTIVPN_KEY_PASSWORD)) {
        *setting_name = NM_SETTING_VPN_SETTING_NAME;
        return TRUE;
    }
    return FALSE;
}

static gboolean
openfortivpn_disconnect(NMVpnServicePlugin *plugin, G_GNUC_UNUSED GError **error)
{
    NMOpenfortivpnPlugin *self = NM_OPENFORTIVPN_PLUGIN(plugin);

    if (self->failing) {
        self->failing = FALSE;
        nm_vpn_service_plugin_failure(plugin, self->failure);
    }
    stop_child(self);
    return TRUE;
}

static void
nm_openfortivpn_plugin_init(G_GNUC_UNUSED NMOpenfortivpnPlugin *self) { }

static void
nm_openfortivpn_plugin_dispose(GObject *obj)
{
    NMOpenfortivpnPlugin *self = NM_OPENFORTIVPN_PLUGIN(obj);

    if (self->cancellable)
        g_cancellable_cancel(self->cancellable);

    if (self->child)
        g_subprocess_force_exit(self->child);

    g_clear_handle_id(&self->kill_timeout_id, g_source_remove);
    g_clear_handle_id(&self->retry_id, g_source_remove);
    forget_session(self);
    g_clear_object(&self->child_stdout);
    g_clear_object(&self->child);
    g_clear_object(&self->cancellable);
    g_clear_pointer(&self->gateway,    g_free);
    g_clear_pointer(&self->tundev,     g_free);
    g_clear_pointer(&self->local_addr, g_free);
    g_clear_pointer(&self->dns_list,   g_strfreev);

    G_OBJECT_CLASS(nm_openfortivpn_plugin_parent_class)->dispose(obj);
}

static void
nm_openfortivpn_plugin_class_init(NMOpenfortivpnPluginClass *klass)
{
    GObjectClass *gobject_class = G_OBJECT_CLASS(klass);
    NMVpnServicePluginClass *vpn_class = NM_VPN_SERVICE_PLUGIN_CLASS(klass);

    gobject_class->dispose = nm_openfortivpn_plugin_dispose;

    signals[SIGNAL_CHILD_EXITED] =
        g_signal_new("child-exited",
                     G_TYPE_FROM_CLASS(klass),
                     G_SIGNAL_RUN_LAST,
                     0, NULL, NULL, NULL,
                     G_TYPE_NONE, 0);
    vpn_class->connect      = openfortivpn_connect;
    vpn_class->need_secrets = openfortivpn_need_secrets;
    vpn_class->disconnect   = openfortivpn_disconnect;
}

NMOpenfortivpnPlugin *
nm_openfortivpn_plugin_new(const char *bus_name, GError **error)
{
    return g_initable_new(NM_TYPE_OPENFORTIVPN_PLUGIN,
                          NULL, error,
                          NM_VPN_SERVICE_PLUGIN_DBUS_SERVICE_NAME, bus_name,
                          NULL);
}

static gboolean opt_persist = FALSE;
static gboolean opt_debug   = FALSE;
static char    *opt_bus_name = NULL;

typedef struct {
    GMainLoop             *loop;
    NMOpenfortivpnPlugin  *plugin;
    gboolean               stopped;
    gboolean               shared_name;
} RuntimeCtx;

static GOptionEntry option_entries[] = {
    { "persist",   0, 0, G_OPTION_ARG_NONE,   &opt_persist,
      "Don't quit after a single disconnect", NULL },
    { "debug",     0, 0, G_OPTION_ARG_NONE,   &opt_debug,
      "Enable verbose logging", NULL },
    { "bus-name",  0, 0, G_OPTION_ARG_STRING, &opt_bus_name,
      "D-Bus name to claim", "NAME" },
    { NULL }
};

static void
maybe_quit(RuntimeCtx *ctx)
{
    if (ctx->stopped && !nm_openfortivpn_plugin_has_child(ctx->plugin))
        g_main_loop_quit(ctx->loop);
}

static void
stop_and_quit(RuntimeCtx *ctx)
{
    openfortivpn_disconnect(NM_VPN_SERVICE_PLUGIN(ctx->plugin), NULL);
    ctx->stopped = TRUE;
    maybe_quit(ctx);
}

static gboolean
on_term(gpointer user_data)
{
    stop_and_quit(user_data);
    return G_SOURCE_REMOVE;
}

static void
on_nm_vanished(G_GNUC_UNUSED GDBusConnection *connection,
               const char      *name,
               gpointer         user_data)
{
    g_message("%s disappeared; stopping openfortivpn service", name);
    stop_and_quit(user_data);
}

static void
on_state_changed(G_GNUC_UNUSED NMVpnServicePlugin *plugin,
                 NMVpnServiceState state,
                 gpointer user_data)
{
    RuntimeCtx *ctx = user_data;

    if (state == NM_VPN_SERVICE_STATE_STOPPED &&
        !(ctx->shared_name && nm_openfortivpn_plugin_awaits_retry(ctx->plugin))) {
        ctx->stopped = TRUE;
        maybe_quit(ctx);
    }
}

static void
on_quit(G_GNUC_UNUSED NMVpnServicePlugin *plugin, gpointer user_data)
{
    stop_and_quit(user_data);
}

static void
on_child_exited_quit(G_GNUC_UNUSED NMOpenfortivpnPlugin *plugin, gpointer user_data)
{
    maybe_quit(user_data);
}

int
main(int argc, char *argv[])
{
    fprintf(stderr, "nm-openfortivpn-service: started, pid=%d\n", getpid());
    fflush(stderr);

    g_autoptr(GError) error = NULL;
    g_autoptr(GOptionContext) opt = g_option_context_new("- NetworkManager FortiVPN plugin");

    g_option_context_add_main_entries(opt, option_entries, NULL);
    if (!g_option_context_parse(opt, &argc, &argv, &error)) {
        g_printerr("%s\n", error->message);
        return EXIT_FAILURE;
    }

    if (opt_debug) {
        const char *cur = g_getenv("G_MESSAGES_DEBUG");
        g_setenv("G_MESSAGES_DEBUG",
                 cur && *cur ? cur : "all", TRUE);
    }

    g_autofree char *bus_name = opt_bus_name
        ? g_strdup(opt_bus_name)
        : g_strdup(NM_DBUS_SERVICE_OPENFORTIVPN);

    g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);

    g_autoptr(NMOpenfortivpnPlugin) plugin = nm_openfortivpn_plugin_new(bus_name, &error);
    if (!plugin) {
        g_printerr("Failed to claim %s: %s\n", bus_name, error->message);
        return EXIT_FAILURE;
    }

    RuntimeCtx runtime = {
        .loop = loop,
        .plugin = plugin,
        .shared_name = !opt_bus_name,
    };
#ifdef OPENFORTIVPN_TEST_PATH
    if (g_getenv("NM_OPENFORTIVPN_TEST_SHARED_NAME"))
        runtime.shared_name = TRUE;
#endif

    g_unix_signal_add(SIGTERM, on_term, &runtime);
    g_unix_signal_add(SIGINT,  on_term, &runtime);

    guint nm_watch_id = g_bus_watch_name(G_BUS_TYPE_SYSTEM,
                                         NM_DBUS_SERVICE,
                                         G_BUS_NAME_WATCHER_FLAGS_NONE,
                                         NULL,
                                         on_nm_vanished,
                                         &runtime,
                                         NULL);

    g_signal_connect(plugin, "child-exited", G_CALLBACK(on_child_exited_quit), &runtime);
    if (!opt_persist) {
        g_signal_connect(plugin, "quit", G_CALLBACK(on_quit), &runtime);
        g_signal_connect(plugin, "state-changed", G_CALLBACK(on_state_changed), &runtime);
    }

    g_main_loop_run(loop);
    g_bus_unwatch_name(nm_watch_id);

    g_signal_handlers_disconnect_by_data(plugin, &runtime);
    return EXIT_SUCCESS;
}
