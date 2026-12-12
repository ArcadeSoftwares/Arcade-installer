#include <gtk/gtk.h>
#include <adwaita.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define APP_KEY "arcade-installer-app"
#define APP_VERSION "1.0.0"

typedef struct {
    GtkWidget *window, *toasts, *stack;
    GtkWidget *icon_fallback;
    GtkWidget *name, *publisher, *meta, *description;
    GtkWidget *loading_spinner, *loading_label;
    GtkWidget *status_box, *status_spinner, *status;
    GtkWidget *cancel, *install, *log_button;
    GtkWidget *log_window;
    GtkTextBuffer *log_buffer;
    char *package_path, *pending_path, *launch_path;
    GString *installer_output;
    guint log_escape_state;
    gboolean log_last_was_cr;
    guint progress_timeout_id;
    gboolean progress_has_report;
    gint progress_reported, progress_estimate;
    gint64 progress_reported_at, progress_estimate_at;
    gboolean package_is_deb, package_is_rpm, package_is_arch, package_is_appimage;
    gboolean pending_is_deb, pending_is_rpm, pending_is_arch, pending_is_appimage;
    gboolean installed, appimage_copying, package_confirmation_open, tools_confirmation_open, closing;
    gboolean installer_confirmation_open;
    gboolean installer_user_cancelled;
    gsize installer_prompt_handled_len;
    guint generation;
    GSubprocess *installer;
    GCancellable *appimage_cancellable;
} App;

typedef struct { char *path; gboolean is_deb, is_rpm, is_arch, is_appimage; guint generation; } LoadJob;

typedef struct { App *app; char *target_path; guint generation; } AppImageCopy;

typedef struct {
    char *name, *version, *publisher, *description;
    goffset size;
} PkgInfo;

static void activate(GtkApplication *application, gpointer user_data);
static void load_package(App *app, const char *path);
static void start_inspection(App *app);
static void on_install(GtkButton *button, gpointer data);
static void maybe_confirm_package_transaction(App *app);
static char *last_line(const char *text);
static const char *find_system_manager(void);

/* ---------- small helpers ---------- */

static gboolean has_program(const char *name) {
    char *p = g_find_program_in_path(name);
    gboolean found = p != NULL;
    g_free(p);
    return found;
}

static char **bounded_argv(char **argv) {
    if (!has_program("timeout")) return NULL;
    GPtrArray *wrapped = g_ptr_array_new();
    g_ptr_array_add(wrapped, "timeout");
    g_ptr_array_add(wrapped, "--signal=TERM");
    g_ptr_array_add(wrapped, "--kill-after=2s");
    g_ptr_array_add(wrapped, "30s");
    for (guint i = 0; argv[i]; i++) g_ptr_array_add(wrapped, argv[i]);
    g_ptr_array_add(wrapped, NULL);
    return (char **)g_ptr_array_free(wrapped, FALSE);
}

static char *nonempty(char *s) {
    if (s && !*s) { g_free(s); return NULL; }
    return s;
}

static char *run_capture(char **argv) {
    enum { MAX_CAPTURE_BYTES = 64 * 1024 };
    char **wrapped = bounded_argv(argv);
    if (!wrapped) return NULL;
    GError *error = NULL;
    GSubprocess *process = g_subprocess_newv((const char * const *)wrapped,
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, &error);
    g_free(wrapped);
    g_clear_error(&error);
    if (!process)
        return NULL;

    GInputStream *stream = g_subprocess_get_stdout_pipe(process);
    GString *out = g_string_sized_new(1024);
    char buffer[4096];
    gboolean failed = FALSE;
    for (;;) {
        gssize count = g_input_stream_read(stream, buffer, sizeof buffer, NULL, &error);
        if (count < 0) {
            failed = TRUE;
            g_subprocess_force_exit(process);
            break;
        }
        if (count == 0)
            break;
        if ((gsize)count > MAX_CAPTURE_BYTES - out->len) {
            failed = TRUE;
            g_subprocess_force_exit(process);
            break;
        }
        g_string_append_len(out, buffer, count);
    }
    g_clear_error(&error);
    gboolean waited = g_subprocess_wait(process, NULL, &error);
    gboolean successful = waited && g_subprocess_get_successful(process);
    g_clear_error(&error);
    g_object_unref(process);
    if (failed || !successful) {
        g_string_free(out, TRUE);
        return NULL;
    }

    char *valid = g_utf8_make_valid(out->str, out->len);
    g_string_free(out, TRUE);
    g_strstrip(valid);
    return valid;
}

static char *pretty_name(const char *raw) {
    char *s = g_strdup(raw);
    gboolean start = TRUE;
    for (char *p = s; *p; p++) {
        if (*p == '-' || *p == '_') { *p = ' '; start = TRUE; }
        else if (*p == ' ') start = TRUE;
        else { if (start) *p = g_ascii_toupper(*p); start = FALSE; }
    }
    return s;
}

static char *fallback_name(const char *path) {
    char *base = g_path_get_basename(path);
    char *dot = strrchr(base, '.');
    if (dot) *dot = '\0';
    char *cut = strchr(base, '_');
    if (cut) *cut = '\0';
    char *pretty = pretty_name(base);
    g_free(base);
    return pretty;
}

static char *clean_person(const char *s) {
    if (!s) return NULL;
    char *c = g_strdup(s);
    char *lt = strchr(c, '<');
    if (lt) *lt = '\0';
    g_strstrip(c);
    return nonempty(c);
}

static char *url_host(const char *url) {
    char *u = g_strstrip(g_strdup(url));
    GUri *uri = g_uri_parse(u, G_URI_FLAGS_PARSE_RELAXED, NULL);
    char *host = NULL;
    if (uri) {
        const char *h = g_uri_get_host(uri);
        if (h && *h) host = g_strdup(g_str_has_prefix(h, "www.") ? h + 4 : h);
        g_uri_unref(uri);
    }
    g_free(u);
    return host;
}

/* ---------- package inspection (runs in a worker thread) ---------- */

static char *control_field(const char *control, const char *field) {
    size_t len = strlen(field);
    char **lines = g_strsplit(control, "\n", -1);
    char *value = NULL;
    for (int i = 0; lines[i]; i++) {
        if (g_ascii_strncasecmp(lines[i], field, len) == 0 && lines[i][len] == ':') {
            value = g_strdup(g_strstrip(lines[i] + len + 1));
            break;
        }
    }
    g_strfreev(lines);
    return nonempty(value);
}

static char *deb_control(const char *path) {
    char *direct[] = { "dpkg-deb", "-f", (char *)path, NULL };
    char *out = run_capture(direct);
    if (out && *out) return out;
    g_free(out);

    /* Fallback that needs only ar and tar, for systems without dpkg. */
    const char *script =
        "for m in control.tar.zst control.tar.xz control.tar.gz control.tar; do\n"
        "  ar p \"$1\" $m 2>/dev/null | tar -xO --wildcards '*control' 2>/dev/null && exit 0\n"
        "done\n"
        "exit 1\n";
    char *fallback[] = { "sh", "-c", (char *)script, "sh", (char *)path, NULL };
    return run_capture(fallback);
}

static char *rpm_line(char **lines, guint n, guint i) {
    if (i >= n) return NULL;
    char *s = g_strdup(lines[i]);
    g_strstrip(s);
    if (!*s || g_str_equal(s, "(none)")) { g_free(s); return NULL; }
    return s;
}

static void pkg_info_free(PkgInfo *i) {
    if (!i) return;
    g_free(i->name); g_free(i->version); g_free(i->publisher);
    g_free(i->description);
    g_free(i);
}

static PkgInfo *inspect_package(const char *path, gboolean is_deb, gboolean is_rpm,
                                gboolean is_arch, gboolean is_appimage) {
    PkgInfo *info = g_new0(PkgInfo, 1);
    char *maintainer = NULL, *homepage = NULL;

    GFile *file = g_file_new_for_path(path);
    GFileInfo *fi = g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_SIZE,
                                      G_FILE_QUERY_INFO_NONE, NULL, NULL);
    if (fi) { info->size = g_file_info_get_size(fi); g_object_unref(fi); }
    g_object_unref(file);

    if (is_deb) {
        char *control = deb_control(path);
        if (control) {
            info->name = control_field(control, "Package");
            info->version = control_field(control, "Version");
            info->description = control_field(control, "Description");
            maintainer = control_field(control, "Maintainer");
            homepage = control_field(control, "Homepage");
            g_free(control);
        }
        if (info->description) {
            char *nl = strchr(info->description, '\n');
            if (nl) *nl = '\0';
        }
        info->publisher = clean_person(maintainer);
    } else if (is_rpm) {
        char *args[] = { "rpm", "-qp", "--qf",
            "%{NAME}\n%{VERSION}-%{RELEASE}\n%{VENDOR}\n%{SUMMARY}\n%{URL}", (char *)path, NULL };
        char *meta = run_capture(args);
        if (meta) {
            char **l = g_strsplit(meta, "\n", 5);
            guint n = g_strv_length(l);
            info->name = rpm_line(l, n, 0);
            info->version = rpm_line(l, n, 1);
            char *vendor = rpm_line(l, n, 2);
            info->publisher = clean_person(vendor);
            g_free(vendor);
            info->description = rpm_line(l, n, 3);
            homepage = rpm_line(l, n, 4);
            g_strfreev(l);
            g_free(meta);
        }
    }

    if ((is_arch || is_appimage) && !info->name) info->name = fallback_name(path);
    if (info->name) {
        char *pretty = pretty_name(info->name);
        g_free(info->name);
        info->name = pretty;
    } else {
        info->name = fallback_name(path);
    }
    if (!info->publisher && homepage) info->publisher = url_host(homepage);

    g_free(maintainer); g_free(homepage);
    return info;
}

static void inspect_thread(GTask *task, gpointer source, gpointer task_data, GCancellable *cancellable) {
    (void)source; (void)cancellable;
    LoadJob *job = task_data;
    g_task_return_pointer(task, inspect_package(job->path, job->is_deb, job->is_rpm,
                                                job->is_arch, job->is_appimage),
                          (GDestroyNotify)pkg_info_free);
}

static void load_job_free(LoadJob *job) { g_free(job->path); g_free(job); }

/* ---------- UI state ---------- */

static void show_page(App *app, const char *name) {
    gtk_stack_set_visible_child_name(GTK_STACK(app->stack), name);
    gtk_spinner_set_spinning(GTK_SPINNER(app->loading_spinner), g_str_equal(name, "loading"));
}

static void toast(App *app, const char *message) {
    adw_toast_overlay_add_toast(ADW_TOAST_OVERLAY(app->toasts), adw_toast_new(message));
}

static void set_status(App *app, const char *text, gboolean busy, gboolean error) {
    gtk_widget_set_visible(app->status_box, text != NULL);
    gtk_widget_set_visible(app->status_spinner, busy);
    if (GTK_IS_PROGRESS_BAR(app->status_spinner)) {
        if (busy) gtk_progress_bar_pulse(GTK_PROGRESS_BAR(app->status_spinner));
        else gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(app->status_spinner), 0.0);
    } else {
        gtk_spinner_set_spinning(GTK_SPINNER(app->status_spinner), busy);
    }
    if (error) gtk_widget_add_css_class(app->status, "error");
    else gtk_widget_remove_css_class(app->status, "error");
    if (text) gtk_label_set_text(GTK_LABEL(app->status), text);
    if (app->log_button) gtk_widget_set_visible(app->log_button, busy || (app->installer_output && app->installer_output->len));
}

static void show_install_log(GtkButton *button, gpointer data) {
    (void)button;
    App *app = data;
    if (app->log_window) {
        gtk_window_present(GTK_WINDOW(app->log_window));
        return;
    }
    app->log_window = gtk_window_new();
    g_object_add_weak_pointer(G_OBJECT(app->log_window), (gpointer *)&app->log_window);
    gtk_window_set_title(GTK_WINDOW(app->log_window), "Installer Log");
    gtk_window_set_default_size(GTK_WINDOW(app->log_window), 560, 360);
    gtk_window_set_transient_for(GTK_WINDOW(app->log_window), GTK_WINDOW(app->window));
    GtkWidget *scroll = gtk_scrolled_window_new();
    GtkWidget *view = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(view), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(view), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(view), TRUE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(view), GTK_WRAP_WORD_CHAR);
    app->log_buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view));
    g_object_add_weak_pointer(G_OBJECT(app->log_buffer), (gpointer *)&app->log_buffer);
    if (app->installer_output && app->installer_output->len)
        gtk_text_buffer_set_text(app->log_buffer, app->installer_output->str, -1);
    else
        gtk_text_buffer_set_text(app->log_buffer, "Waiting for installer output…", -1);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), view);
    gtk_window_set_child(GTK_WINDOW(app->log_window), scroll);
    gtk_window_present(GTK_WINDOW(app->log_window));
}

static void append_installer_log(App *app, const char *text) {
    if (!text || !*text) return;
    if (!app->installer_output) app->installer_output = g_string_new(NULL);
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (app->log_escape_state == 1) {
            if (*p == '[') app->log_escape_state = 2;       /* CSI */
            else if (*p == ']') app->log_escape_state = 3;  /* OSC */
            else if (*p >= 0x20 && *p <= 0x2f) app->log_escape_state = 5; /* ESC intermediate */
            else app->log_escape_state = 0;                 /* single ESC */
            continue;
        }
        if (app->log_escape_state == 2) {
            if (*p >= 0x40 && *p <= 0x7e) app->log_escape_state = 0;
            continue;
        }
        if (app->log_escape_state == 3) {
            if (*p == '\a') app->log_escape_state = 0;
            else if (*p == 0x1b) app->log_escape_state = 4;
            continue;
        }
        if (app->log_escape_state == 4) {
            app->log_escape_state = *p == '\\' ? 0 : 3;
            continue;
        }
        if (app->log_escape_state == 5) {
            if (*p >= 0x30 && *p <= 0x7e) app->log_escape_state = 0;
            continue;
        }
        if (*p == 0x1b) { app->log_escape_state = 1; continue; }
        if (*p == '\r') {
            if (!app->installer_output->len || app->installer_output->str[app->installer_output->len - 1] != '\n')
                g_string_append_c(app->installer_output, '\n');
            app->log_last_was_cr = TRUE;
        } else if (*p == '\n' && app->log_last_was_cr) {
            app->log_last_was_cr = FALSE;
        } else if (*p == '\n' || *p == '\t' || (*p >= 0x20 && *p != 0x7f)) {
            g_string_append_c(app->installer_output, (char)*p);
            app->log_last_was_cr = FALSE;
        } else {
            app->log_last_was_cr = FALSE;
        }
    }
    if (app->installer_output->len > 32768) {
        gsize removed = app->installer_output->len - 32768;
        g_string_erase(app->installer_output, 0, removed);
        app->installer_prompt_handled_len = app->installer_prompt_handled_len > removed
            ? app->installer_prompt_handled_len - removed : 0;
    }
    if (app->log_buffer) {
        char *valid = g_utf8_make_valid(app->installer_output->str, app->installer_output->len);
        gtk_text_buffer_set_text(app->log_buffer, valid, -1);
        g_free(valid);
        GtkTextIter end;
        gtk_text_buffer_get_end_iter(app->log_buffer, &end);
        gtk_text_buffer_place_cursor(app->log_buffer, &end);
    }
    if (app->log_button) gtk_widget_set_visible(app->log_button, TRUE);
}

static const char *find_manager(gboolean is_deb, gboolean is_rpm, gboolean is_arch) {
    if (!has_program("pkexec")) return NULL;
    const char *mgr = find_system_manager();
    if (!mgr) return NULL;
    if (is_deb && g_str_equal(mgr, "apt-get")) return mgr;
    if (is_rpm && (g_str_equal(mgr, "dnf") || g_str_equal(mgr, "zypper") ||
                   g_str_equal(mgr, "yum"))) return mgr;
    if (is_arch && g_str_equal(mgr, "pacman")) return mgr;
    return NULL;
}

static void show_package(App *app, const PkgInfo *info) {
    gtk_label_set_text(GTK_LABEL(app->name), info->name);
    char *publisher = info->publisher
        ? g_strdup_printf("Publisher (unverified): %s", info->publisher)
        : g_strdup("Publisher metadata unavailable");
    gtk_label_set_text(GTK_LABEL(app->publisher), publisher);
    g_free(publisher);
    gtk_label_set_text(GTK_LABEL(app->description), info->description ? info->description : "");
    gtk_widget_set_visible(app->description, info->description != NULL);

    GString *meta = g_string_new(NULL);
    if (info->version) g_string_append_printf(meta, "Version %s", info->version);
    if (info->size > 0) {
        char *size = g_format_size(info->size);
        if (meta->len) g_string_append(meta, " · ");
        g_string_append(meta, size);
        g_free(size);
    }
    gtk_label_set_text(GTK_LABEL(app->meta), meta->str);
    gtk_widget_set_visible(app->meta, meta->len > 0);
    g_string_free(meta, TRUE);

    gtk_widget_set_visible(app->icon_fallback, TRUE);

    app->installed = FALSE;
    gtk_button_set_label(GTK_BUTTON(app->install), "Install");
    gtk_button_set_label(GTK_BUTTON(app->cancel), "Cancel");
    gtk_widget_remove_css_class(app->cancel, "flat");
    gtk_widget_add_css_class(app->cancel, "cancel-pill");
    gtk_widget_set_visible(app->cancel, TRUE);
    gtk_widget_set_sensitive(app->cancel, TRUE);
    gtk_widget_set_sensitive(app->install, TRUE);
    set_status(app, NULL, FALSE, FALSE);

    if (!app->package_is_appimage &&
        !find_manager(app->package_is_deb, app->package_is_rpm, app->package_is_arch)) {
        gtk_widget_set_sensitive(app->install, FALSE);
        set_status(app, app->package_is_deb
            ? "This system does not have a Debian package manager."
            : app->package_is_rpm ? "This system does not have an RPM package manager."
            : "This system does not have pacman for Arch packages.", FALSE, FALSE);
    }
    show_page(app, "package");
}

static void inspect_done(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    App *app = data;
    LoadJob *job = g_task_get_task_data(G_TASK(result));
    guint generation = job->generation;
    char *path = g_strdup(job->path);
    PkgInfo *info = g_task_propagate_pointer(G_TASK(result), NULL);

    if (generation != app->generation || !info) {
        pkg_info_free(info);
        g_free(path);
        return;
    }
    g_free(app->package_path);
    app->package_path = path;
    app->package_is_deb = job->is_deb;
    app->package_is_rpm = job->is_rpm;
    app->package_is_arch = job->is_arch;
    app->package_is_appimage = job->is_appimage;

    g_clear_pointer(&app->launch_path, g_free);

    show_package(app, info);
    pkg_info_free(info);
}

static void start_inspection(App *app) {
    app->generation++;
    gtk_label_set_text(GTK_LABEL(app->loading_label), "Reading package…");
    show_page(app, "loading");

    LoadJob *job = g_new0(LoadJob, 1);
    job->path = g_strdup(app->pending_path);
    job->is_deb = app->pending_is_deb;
    job->is_rpm = app->pending_is_rpm;
    job->is_arch = app->pending_is_arch;
    job->is_appimage = app->pending_is_appimage;
    job->generation = app->generation;

    GTask *task = g_task_new(NULL, NULL, inspect_done, app);
    g_task_set_task_data(task, job, (GDestroyNotify)load_job_free);
    g_task_run_in_thread(task, inspect_thread);
    g_object_unref(task);
}

/* ---------- optional inspection tools ---------- */

static void tools_done(GObject *source, GAsyncResult *result, gpointer data) {
    App *app = data;
    GError *error = NULL;
    char *out = NULL, *err = NULL;
    gboolean communicated = g_subprocess_communicate_utf8_finish(
        G_SUBPROCESS(source), result, &out, &err, &error);
    gboolean success = communicated && g_subprocess_get_successful(G_SUBPROCESS(source));
    g_clear_object(&app->installer);
    if (!success) {
        char *detail = last_line(err && *err ? err : out);
        toast(app, detail ? detail : error ? error->message
                    : "Could not install package inspection tools. Continuing without them.");
        g_free(detail);
    }
    g_free(out);
    g_free(err);
    g_clear_error(&error);
    start_inspection(app);
}

static char *os_release_field(const char *key) {
    char *contents = NULL;
    if (!g_file_get_contents("/etc/os-release", &contents, NULL, NULL)) return NULL;
    char *prefix = g_strconcat(key, "=", NULL);
    char **lines = g_strsplit(contents, "\n", -1);
    char *value = NULL;
    for (guint i = 0; lines[i]; i++) {
        if (!g_str_has_prefix(lines[i], prefix)) continue;
        value = g_strdup(lines[i] + strlen(prefix));
        g_strstrip(value);
        gsize len = strlen(value);
        if (len >= 2 && ((value[0] == '"' && value[len - 1] == '"') ||
                         (value[0] == '\'' && value[len - 1] == '\''))) {
            memmove(value, value + 1, len - 2);
            value[len - 2] = '\0';
        }
        break;
    }
    g_strfreev(lines);
    g_free(prefix);
    g_free(contents);
    return nonempty(value);
}

static gboolean distro_field_matches(const char *id, const char *id_like,
                                     const char * const *names) {
    for (guint i = 0; names[i]; i++)
        if ((id && g_str_equal(id, names[i]))) return TRUE;
    char **tokens = g_strsplit_set(id_like ? id_like : "", " \t", -1);
    gboolean matches = FALSE;
    for (guint i = 0; tokens[i] && !matches; i++) {
        for (guint j = 0; names[j]; j++) {
            if (g_str_equal(tokens[i], names[j])) { matches = TRUE; break; }
        }
    }
    g_strfreev(tokens);
    return matches;
}

static const char *find_system_manager(void) {
    char *id = os_release_field("ID");
    char *id_like = os_release_field("ID_LIKE");
    const char *mgr = NULL;
    const char * const debian[] = { "debian", "ubuntu", "linuxmint", "pop", "elementary", NULL };
    const char * const rpm[] = { "fedora", "rhel", "centos", "rocky", "almalinux", "ol", NULL };
    const char * const suse[] = { "opensuse", "opensuse-leap", "opensuse-tumbleweed", "suse", NULL };
    const char * const arch[] = { "arch", "manjaro", "endeavouros", "garuda", NULL };

    if (distro_field_matches(id, id_like, debian) && has_program("apt-get")) mgr = "apt-get";
    else if (distro_field_matches(id, id_like, rpm)) {
        if (has_program("dnf")) mgr = "dnf";
        else if (has_program("yum")) mgr = "yum";
    } else if (distro_field_matches(id, id_like, suse) && has_program("zypper")) mgr = "zypper";
    else if (distro_field_matches(id, id_like, arch) && has_program("pacman")) mgr = "pacman";
    g_free(id);
    g_free(id_like);
    return mgr;
}

static void install_tools(App *app) {
    const char *mgr = find_system_manager();
    if (!mgr || !has_program("pkexec")) {
        toast(app, "No supported system package manager and password helper are available to fetch the inspection tools.");
        start_inspection(app);
        return;
    }

    gboolean pacman = g_str_equal(mgr, "pacman");
    GPtrArray *a = g_ptr_array_new();
    g_ptr_array_add(a, "pkexec");
    if (g_str_equal(mgr, "apt-get")) {
        g_ptr_array_add(a, "env");
        g_ptr_array_add(a, "DEBIAN_FRONTEND=noninteractive");
    }
    g_ptr_array_add(a, (gpointer)mgr);
    if (pacman) { g_ptr_array_add(a, "-S"); g_ptr_array_add(a, "--noconfirm"); }
    else {
        g_ptr_array_add(a, "install");
        if (g_str_equal(mgr, "apt-get")) g_ptr_array_add(a, "--no-remove");
        g_ptr_array_add(a, "-y");
    }
    if (pacman && app->pending_is_deb) {
        const char *tools[] = { "binutils", "tar", "zstd", "xz", "gzip", "bzip2", "lz4", NULL };
        for (guint i = 0; tools[i]; i++) g_ptr_array_add(a, (gpointer)tools[i]);
    } else if (app->pending_is_deb) g_ptr_array_add(a, "dpkg");
    else g_ptr_array_add(a, pacman ? "rpm-tools" : "rpm");
    g_ptr_array_add(a, NULL);
    char **argv = (char **)g_ptr_array_free(a, FALSE);

    GError *error = NULL;
    app->installer = g_subprocess_newv((const char * const *)argv,
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, &error);
    g_free(argv);
    if (!app->installer) {
        toast(app, error ? error->message : "Could not start the package tool download.");
        g_clear_error(&error);
        start_inspection(app);
        return;
    }
    gtk_label_set_text(GTK_LABEL(app->loading_label), "Installing package tools…");
    show_page(app, "loading");
    g_subprocess_communicate_utf8_async(app->installer, NULL, NULL, tools_done, app);
}

static void tools_response(AdwAlertDialog *dialog, const char *response, gpointer data) {
    (void)dialog;
    App *app = data;
    app->tools_confirmation_open = FALSE;
    if (g_str_equal(response, "install")) install_tools(app);
    else start_inspection(app);
}

static void ask_to_install_tools(App *app) {
    AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new("Package tools are missing",
        app->pending_is_deb
            ? "Install package inspection tools from your configured software repositories with administrator access? This may also install dependencies. The selected application will not be installed yet."
            : "Install RPM inspection tools from your configured software repositories with administrator access? This may also install dependencies. The selected application will not be installed yet."));
    adw_alert_dialog_add_response(dialog, "cancel", "Not Now");
    adw_alert_dialog_add_response(dialog, "install", "Install Tools");
    adw_alert_dialog_set_response_appearance(dialog, "install", ADW_RESPONSE_SUGGESTED);
    adw_alert_dialog_set_default_response(dialog, "cancel");
    adw_alert_dialog_set_close_response(dialog, "cancel");
    g_signal_connect(dialog, "response", G_CALLBACK(tools_response), app);
    app->tools_confirmation_open = TRUE;
    adw_dialog_present(ADW_DIALOG(dialog), app->window);
}

static gboolean is_appimage_file(const char *path) {
    int fd = g_open(path, O_RDONLY, 0);
    if (fd < 0) return FALSE;
    unsigned char magic[4];
    ssize_t count = read(fd, magic, sizeof magic);
    close(fd);
    return count == (ssize_t)sizeof magic && magic[0] == 0x7f &&
           magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F';
}

static void load_package(App *app, const char *path) {
    if (app->installer || app->package_confirmation_open || app->tools_confirmation_open) {
        toast(app, "Wait for the current package operation to finish before choosing another file.");
        return;
    }
    char *lower = g_ascii_strdown(path, -1);
    gboolean deb = g_str_has_suffix(lower, ".deb");
    gboolean rpm = g_str_has_suffix(lower, ".rpm");
    gboolean arch = g_str_has_suffix(lower, ".pkg.tar") ||
        g_str_has_suffix(lower, ".pkg.tar.gz") || g_str_has_suffix(lower, ".pkg.tar.xz") ||
        g_str_has_suffix(lower, ".pkg.tar.zst");
    gboolean appimage = g_str_has_suffix(lower, ".appimage");
    g_free(lower);
    if (!deb && !rpm && !arch && !appimage) {
        toast(app, "Supported files: .deb, .rpm, AppImage, or native Arch .pkg.tar packages. Generic archives and macOS .pkg files are not installable packages.");
        return;
    }
    if (appimage && !is_appimage_file(path)) {
        toast(app, "This file does not have a Linux executable header.");
        return;
    }
    if (app->appimage_copying && app->appimage_cancellable)
        g_cancellable_cancel(app->appimage_cancellable);
    app->generation++;
    g_free(app->pending_path);
    app->pending_path = g_strdup(path);
    app->pending_is_deb = deb;
    app->pending_is_rpm = rpm;
    app->pending_is_arch = arch;
    app->pending_is_appimage = appimage;

    gboolean missing = deb ? !(has_program("dpkg-deb") || (has_program("ar") && has_program("tar")))
                           : rpm && !has_program("rpm");
    if (missing) {
        ask_to_install_tools(app);
        return;
    }
    start_inspection(app);
}

/* ---------- install ---------- */

static char *last_line(const char *text) {
    if (!text) return NULL;
    char *copy = g_strstrip(g_strdup(text));
    char *nl = strrchr(copy, '\n');
    char *line = g_strdup(nl ? nl + 1 : copy);
    g_free(copy);
    g_strstrip(line);
    return nonempty(line);
}

static void set_install_progress(App *app, gint value, gboolean approximate) {
    value = CLAMP(value, 0, 99);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(app->status_spinner), value / 100.0);
    char *label = g_strdup_printf(approximate ? "Installing… ~%d%%" : "Installing… %d%%", value);
    gtk_label_set_text(GTK_LABEL(app->status), label);
    g_free(label);
}

static gboolean install_progress_tick(gpointer data) {
    App *app = data;
    if (!app->installer) {
        app->progress_timeout_id = 0;
        return G_SOURCE_REMOVE;
    }
    if (app->installer_confirmation_open) {
        set_status(app, "Waiting for your confirmation…", TRUE, FALSE);
        return G_SOURCE_CONTINUE;
    }

    gint64 now = g_get_monotonic_time();
    gboolean report_is_fresh = app->progress_has_report && now - app->progress_reported_at < 3 * G_USEC_PER_SEC;
    if (!report_is_fresh && app->progress_estimate < 95 &&
        now - app->progress_estimate_at >= 2 * G_USEC_PER_SEC) {
        app->progress_estimate++;
        app->progress_estimate_at = now;
    }

    gboolean approximate = !report_is_fresh || app->progress_estimate > app->progress_reported;
    gint value = app->progress_has_report
        ? MAX(app->progress_estimate, app->progress_reported)
        : app->progress_estimate;
    set_install_progress(app, value, approximate);
    return G_SOURCE_CONTINUE;
}

static void stop_install_progress(App *app) {
    if (app->progress_timeout_id) {
        g_source_remove(app->progress_timeout_id);
        app->progress_timeout_id = 0;
    }
}

static void install_finished(GObject *source, GAsyncResult *result, gpointer data) {
    App *app = data;
    char *out = NULL, *err_text = NULL;
    GError *error = NULL;
    gboolean ok = g_subprocess_wait_finish(G_SUBPROCESS(source), result, &error);
    gboolean success = ok && g_subprocess_get_successful(G_SUBPROCESS(source));
    int exit_code = (ok && g_subprocess_get_if_exited(G_SUBPROCESS(source)))
        ? g_subprocess_get_exit_status(G_SUBPROCESS(source)) : -1;

    stop_install_progress(app);
    app->installer_confirmation_open = FALSE;
    gtk_widget_set_sensitive(app->install, TRUE);
    gtk_widget_set_sensitive(app->cancel, TRUE);

    if (app->installer_user_cancelled) {
        set_status(app, "Installation was cancelled.", FALSE, FALSE);
    } else if (success) {
        app->installed = TRUE;
        gtk_button_set_label(GTK_BUTTON(app->cancel), "Done");
        gtk_widget_remove_css_class(app->cancel, "cancel-pill");
        gtk_widget_add_css_class(app->cancel, "flat");
        gtk_button_set_label(GTK_BUTTON(app->install), "Installed");
        gtk_widget_set_sensitive(app->install, FALSE);
        gtk_widget_set_visible(app->cancel, TRUE);
        set_status(app, "Installed successfully.", FALSE, FALSE);
    } else if (exit_code == 126) {
        set_status(app, "Installation was cancelled.", FALSE, FALSE);
    } else if (exit_code == 127) {
        set_status(app, "Authentication failed. Please try again.", FALSE, TRUE);
    } else {
        char *detail = last_line(err_text && *err_text ? err_text : out ? out : app->installer_output ? app->installer_output->str : NULL);
        set_status(app, detail ? detail : (error ? error->message : "The package could not be installed."),
                   FALSE, TRUE);
        g_free(detail);
    }
    g_clear_error(&error);
    g_free(out);
    g_free(err_text);
    g_clear_object(&app->installer);
}

static void install_output_read(GObject *source, GAsyncResult *result, gpointer data) {
    App *app = data;
    GError *error = NULL;
    GBytes *bytes = g_input_stream_read_bytes_finish(G_INPUT_STREAM(source), result, &error);
    if (!bytes) {
        append_installer_log(app, error ? error->message : "Could not read installer output.");
        g_clear_error(&error);
        g_subprocess_wait_async(app->installer, NULL, install_finished, app);
        return;
    }
    gsize n = 0;
    const char *chunk = g_bytes_get_data(bytes, &n);
    if (n) {
        char *clean_chunk = g_strndup(chunk, n);
        append_installer_log(app, clean_chunk);
        maybe_confirm_package_transaction(app);
        const char *pct = g_strrstr(clean_chunk, "%");
        if (pct) {
            const char *p = pct;
            while (p > clean_chunk && g_ascii_isspace(p[-1])) p--;
            const char *end = p;
            while (p > clean_chunk && g_ascii_isdigit(p[-1])) p--;
            if (p < end) {
                char *number = g_strndup(p, end - p);
                gint value = MIN(CLAMP(atoi(number), 0, 100), 99);
                app->progress_has_report = TRUE;
                app->progress_reported = value;
                app->progress_reported_at = g_get_monotonic_time();
                app->progress_estimate = MAX(app->progress_estimate, value);
                app->progress_estimate_at = app->progress_reported_at;
                set_install_progress(app, MAX(app->progress_estimate, value),
                                     app->progress_estimate > value);
                g_free(number);
            }
        }
        g_free(clean_chunk);
    }
    gboolean eof = n == 0;
    g_bytes_unref(bytes);
    if (eof) g_subprocess_wait_async(app->installer, NULL, install_finished, app);
    else g_input_stream_read_bytes_async(G_INPUT_STREAM(source), 4096, G_PRIORITY_DEFAULT, NULL, install_output_read, app);
}

static void set_installed_state(App *app, const char *message) {
    app->installed = TRUE;
    gtk_button_set_label(GTK_BUTTON(app->cancel), "Done");
    gtk_widget_remove_css_class(app->cancel, "cancel-pill");
    gtk_widget_add_css_class(app->cancel, "flat");
    gtk_button_set_label(GTK_BUTTON(app->install), "Open");
    gtk_widget_set_sensitive(app->install, app->launch_path != NULL);
    gtk_widget_set_sensitive(app->cancel, TRUE);
    set_status(app, message, FALSE, FALSE);
}

static void appimage_launch_done(GObject *source, GAsyncResult *result, gpointer data) {
    App *app = data;
    GError *error = NULL;
    gboolean waited = g_subprocess_wait_finish(G_SUBPROCESS(source), result, &error);
    if (!app->closing && (!waited || !g_subprocess_get_successful(G_SUBPROCESS(source)))) {
        set_status(app, "The AppImage could not start. It may require FUSE support on this system.",
                   FALSE, TRUE);
    }
    g_clear_error(&error);
}

static void appimage_copy_free(AppImageCopy *copy) {
    if (!copy) return;
    g_free(copy->target_path);
    g_free(copy);
}

static void appimage_copy_done(GObject *source, GAsyncResult *result, gpointer data) {
    AppImageCopy *copy = data;
    App *app = copy->app;
    GError *error = NULL;
    gboolean copied = g_file_copy_finish(G_FILE(source), result, &error);
    gboolean cancelled = error && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
    app->appimage_copying = FALSE;
    g_clear_object(&app->appimage_cancellable);

    if (app->closing || copy->generation != app->generation) {
        GFile *target = g_file_new_for_path(copy->target_path);
        g_file_delete(target, NULL, NULL);
        g_object_unref(target);
        g_clear_error(&error);
        appimage_copy_free(copy);
        return;
    }

    if (copied && g_file_test(copy->target_path, G_FILE_TEST_IS_SYMLINK)) {
        GFile *target = g_file_new_for_path(copy->target_path);
        g_file_delete(target, NULL, NULL);
        g_object_unref(target);
        copied = FALSE;
        g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
                            "The copied AppImage is a symbolic link.");
    }
    if (copied) {
        int fd = g_open(copy->target_path, O_RDONLY | O_NOFOLLOW, 0);
        if (fd < 0 || fchmod(fd, 0700) != 0) {
            int saved_errno = errno;
            copied = FALSE;
            g_set_error(&error, G_IO_ERROR, g_io_error_from_errno(saved_errno),
                        "Could not safely make the AppImage executable: %s",
                        g_strerror(saved_errno));
        }
        if (fd >= 0) close(fd);
    }

    gtk_widget_set_sensitive(app->install, TRUE);
    gtk_widget_set_sensitive(app->cancel, TRUE);
    if (!copied) {
        GFile *target = g_file_new_for_path(copy->target_path);
        g_file_delete(target, NULL, NULL);
        g_object_unref(target);
        if (!cancelled)
            set_status(app, error ? error->message : "Could not copy the AppImage.", FALSE, TRUE);
        g_clear_error(&error);
        appimage_copy_free(copy);
        return;
    }

    g_free(app->launch_path);
    app->launch_path = g_strdup(copy->target_path);
    char *message = g_strdup_printf("AppImage installed in %s", copy->target_path);
    set_installed_state(app, message);
    g_free(message);
    appimage_copy_free(copy);
}

static void install_appimage(App *app) {
    char *directory = g_build_filename(g_get_home_dir(), "Applications", NULL);
    if (g_mkdir_with_parents(directory, 0700) != 0) {
        set_status(app, "Could not create the per-user applications folder.", FALSE, TRUE);
        g_free(directory);
        return;
    }

    char *base = g_path_get_basename(app->package_path);
    char *target = NULL;
    for (guint i = 1; i < 10000; i++) {
        g_free(target);
        char *name = i == 1 ? g_strdup(base) : g_strdup_printf("%s-%u", base, i);
        target = g_build_filename(directory, name, NULL);
        g_free(name);
        if (!g_file_test(target, G_FILE_TEST_EXISTS) && !g_file_test(target, G_FILE_TEST_IS_SYMLINK))
            break;
        g_clear_pointer(&target, g_free);
    }
    g_free(base);
    g_free(directory);
    if (!target) {
        set_status(app, "Could not choose a free filename for this AppImage.", FALSE, TRUE);
        return;
    }

    AppImageCopy *copy = g_new0(AppImageCopy, 1);
    copy->app = app;
    copy->target_path = target;
    copy->generation = app->generation;
    GFile *source = g_file_new_for_path(app->package_path);
    GFile *destination = g_file_new_for_path(target);
    app->appimage_cancellable = g_cancellable_new();
    app->appimage_copying = TRUE;
    gtk_widget_set_sensitive(app->install, FALSE);
    gtk_widget_set_sensitive(app->cancel, FALSE);
    set_status(app, "Copying AppImage into your user applications folder…", TRUE, FALSE);
    g_file_copy_async(source, destination, G_FILE_COPY_NONE, G_PRIORITY_DEFAULT,
                      app->appimage_cancellable, NULL, NULL, appimage_copy_done, copy);
    g_object_unref(source);
    g_object_unref(destination);
}

static void start_native_install(App *app) {
    const char *mgr = find_manager(app->package_is_deb, app->package_is_rpm,
                                   app->package_is_arch);
    if (!mgr) {
        gtk_widget_set_sensitive(app->install, TRUE);
        set_status(app, "No compatible system package manager is available.", FALSE, TRUE);
        return;
    }

    GPtrArray *args = g_ptr_array_new();
    g_ptr_array_add(args, "pkexec");
    g_ptr_array_add(args, "env");
    g_ptr_array_add(args, "LC_ALL=C");
    if (app->package_is_deb) {
        g_ptr_array_add(args, (gpointer)mgr);
        g_ptr_array_add(args, "install");
        g_ptr_array_add(args, "--no-remove");
    } else if (app->package_is_rpm) {
        g_ptr_array_add(args, (gpointer)mgr);
        g_ptr_array_add(args, "install");
    } else {
        g_ptr_array_add(args, (gpointer)mgr);
        g_ptr_array_add(args, "-U");
    }
    g_ptr_array_add(args, app->package_path);
    g_ptr_array_add(args, NULL);
    char **argv = (char **)g_ptr_array_free(args, FALSE);

    GError *error = NULL;
    app->installer = g_subprocess_newv((const char * const *)argv,
        G_SUBPROCESS_FLAGS_STDIN_PIPE | G_SUBPROCESS_FLAGS_STDOUT_PIPE |
        G_SUBPROCESS_FLAGS_STDERR_MERGE, &error);
    g_free(argv);
    if (!app->installer) {
        gtk_widget_set_sensitive(app->install, TRUE);
        set_status(app, error ? error->message : "Could not start the package manager.", FALSE, TRUE);
        g_clear_error(&error);
        return;
    }

    gtk_widget_set_sensitive(app->install, FALSE);
    gtk_widget_set_sensitive(app->cancel, FALSE);
    if (app->installer_output) g_string_free(app->installer_output, TRUE);
    app->installer_output = g_string_new(NULL);
    app->log_escape_state = 0;
    app->log_last_was_cr = FALSE;
    app->installer_confirmation_open = FALSE;
    app->installer_user_cancelled = FALSE;
    app->installer_prompt_handled_len = 0;
    app->progress_has_report = FALSE;
    app->progress_reported = 0;
    app->progress_estimate = 0;
    app->progress_reported_at = 0;
    app->progress_estimate_at = g_get_monotonic_time();
    set_status(app, "Installing… 0%", TRUE, FALSE);
    app->progress_timeout_id = g_timeout_add_seconds(1, install_progress_tick, app);
    g_input_stream_read_bytes_async(g_subprocess_get_stdout_pipe(app->installer), 4096,
        G_PRIORITY_DEFAULT, NULL, install_output_read, app);
}

static void package_install_response(AdwAlertDialog *dialog, const char *response, gpointer data) {
    (void)dialog;
    App *app = data;
    app->package_confirmation_open = FALSE;
    if (g_str_equal(response, "install")) {
        if (app->package_is_appimage) install_appimage(app);
        else start_native_install(app);
    }
    else gtk_widget_set_sensitive(app->install, TRUE);
}

static void installer_prompt_response(AdwAlertDialog *dialog, const char *response, gpointer data) {
    (void)dialog;
    App *app = data;
    app->installer_confirmation_open = FALSE;
    if (!app->installer) return;
    app->installer_user_cancelled = !g_str_equal(response, "proceed");

    const char *answer = g_str_equal(response, "proceed") ? "y\n" : "n\n";
    GOutputStream *input = g_subprocess_get_stdin_pipe(app->installer);
    GError *error = NULL;
    gsize written = 0;
    gboolean sent = input && g_output_stream_write_all(input, answer, 2, &written, NULL, &error) &&
                    written == 2 && g_output_stream_flush(input, NULL, &error);
    if (!sent)
        set_status(app, error ? error->message : "Could not send your response to the package manager.",
                   FALSE, TRUE);
    g_clear_error(&error);
}

static void maybe_confirm_package_transaction(App *app) {
    if (!app->installer || app->installer_confirmation_open || !app->installer_output)
        return;
    gsize length = app->installer_output->len;
    if (length <= app->installer_prompt_handled_len) return;

    gsize start = app->installer_prompt_handled_len > 9
        ? app->installer_prompt_handled_len - 9 : 0;
    char *tail = g_ascii_strdown(app->installer_output->str + start, length - start);
    const char *markers[] = { "[y/n", "[yes/no", "(y/n", "(yes/no", NULL };
    char *prompt = NULL;
    gsize marker_len = 0;
    for (guint i = 0; markers[i] && !prompt; i++) {
        char *candidate = strstr(tail, markers[i]);
        while (candidate && start + (gsize)(candidate - tail) + strlen(markers[i]) <=
                              app->installer_prompt_handled_len)
            candidate = strstr(candidate + 1, markers[i]);
        if (candidate) {
            prompt = candidate;
            marker_len = strlen(markers[i]);
        }
    }
    gboolean asks_confirmation = prompt != NULL;
    gsize prompt_end = asks_confirmation
        ? start + (gsize)(prompt - tail) + marker_len : 0;
    g_free(tail);
    if (!asks_confirmation) return;

    app->installer_prompt_handled_len = prompt_end;
    app->installer_confirmation_open = TRUE;
    AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(
        "Confirm package changes",
        "The system package manager is asking to continue. Review its proposed changes in View Log, then choose whether to proceed."));
    adw_alert_dialog_add_response(dialog, "cancel", "Cancel Install");
    adw_alert_dialog_add_response(dialog, "proceed", "Proceed");
    adw_alert_dialog_set_response_appearance(dialog, "proceed", ADW_RESPONSE_DESTRUCTIVE);
    adw_alert_dialog_set_default_response(dialog, "cancel");
    adw_alert_dialog_set_close_response(dialog, "cancel");
    g_signal_connect(dialog, "response", G_CALLBACK(installer_prompt_response), app);
    adw_dialog_present(ADW_DIALOG(dialog), app->window);
}

static void on_install(GtkButton *button, gpointer data) {
    (void)button;
    App *app = data;
    if (app->installed) {
        if (app->launch_path) {
            char *argv[] = { app->launch_path, NULL };
            GError *error = NULL;
            GSubprocess *process = g_subprocess_newv((const char * const *)argv,
                                                     G_SUBPROCESS_FLAGS_NONE, &error);
            if (!process) {
                set_status(app, error ? error->message : "Could not open the installed application.",
                           FALSE, TRUE);
                g_clear_error(&error);
            } else {
                g_subprocess_wait_async(process, NULL, appimage_launch_done, app);
                g_object_unref(process);
            }
        }
        return;
    }
    if (!app->package_path || app->installer || app->appimage_copying) return;
    const char *mgr = app->package_is_appimage ? NULL
        : find_manager(app->package_is_deb, app->package_is_rpm, app->package_is_arch);
    if (!app->package_is_appimage && !mgr) return;
    char *message = app->package_is_appimage
        ? g_strdup_printf(
            "Copy %s to your Applications folder and make it executable? This file has not been verified. When opened, it will run with your user permissions and can access your files. Continue only if you trust where it came from.",
            gtk_label_get_text(GTK_LABEL(app->name)))
        : g_strdup_printf(
            "Install %s through %s with administrator access? Its setup scripts will run with administrator rights. The package manager will show its proposed changes and ask you before applying them. The publisher details come from the package and have not been verified. Continue only if you trust where it came from.",
            gtk_label_get_text(GTK_LABEL(app->name)), mgr);
    AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new(
        app->package_is_appimage ? "Review AppImage" : "Review package installation", message));
    g_free(message);
    adw_alert_dialog_add_response(dialog, "cancel", "Cancel");
    adw_alert_dialog_add_response(dialog, "install", "Install");
    adw_alert_dialog_set_response_appearance(dialog, "install", ADW_RESPONSE_DESTRUCTIVE);
    adw_alert_dialog_set_close_response(dialog, "cancel");
    g_signal_connect(dialog, "response", G_CALLBACK(package_install_response), app);
    app->package_confirmation_open = TRUE;
    gtk_widget_set_sensitive(app->install, FALSE);
    adw_dialog_present(ADW_DIALOG(dialog), app->window);
}

static void on_cancel(GtkButton *button, gpointer data) {
    (void)button;
    App *app = data;
    app->closing = TRUE;
    if (app->appimage_cancellable) g_cancellable_cancel(app->appimage_cancellable);
    if (app->installer) g_subprocess_force_exit(app->installer);
    gtk_window_close(GTK_WINDOW(app->window));
}

static gboolean on_window_close_request(GtkWindow *window, gpointer data) {
    (void)window;
    App *app = data;
    if (app->installer) {
        toast(app, "Please wait for the system package manager to finish.");
        return TRUE;
    }
    if (app->package_confirmation_open || app->tools_confirmation_open) {
        toast(app, "Close the open confirmation dialog before closing Arcade Installer.");
        return TRUE;
    }
    if (app->appimage_copying) {
        app->closing = TRUE;
        if (app->appimage_cancellable) g_cancellable_cancel(app->appimage_cancellable);
    }
    return FALSE;
}

/* ---------- file selection ---------- */

static void on_package_selected(GObject *source, GAsyncResult *result, gpointer data) {
    App *app = data;
    GFile *file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(source), result, NULL);
    if (!file) return;
    char *path = g_file_get_path(file);
    if (path) load_package(app, path);
    g_free(path);
    g_object_unref(file);
}

static void on_open_package(GtkButton *button, gpointer data) {
    (void)button;
    App *app = data;
    GtkFileDialog *dialog = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dialog, "Choose a Package");
    GtkFileFilter *filter = gtk_file_filter_new();
    gtk_file_filter_set_name(filter, "Supported Linux installers (.deb, .rpm, AppImage, Arch package)");
    gtk_file_filter_add_suffix(filter, "deb");
    gtk_file_filter_add_suffix(filter, "rpm");
    gtk_file_filter_add_suffix(filter, "AppImage");
    gtk_file_filter_add_suffix(filter, "appimage");
    gtk_file_filter_add_suffix(filter, "pkg.tar");
    gtk_file_filter_add_suffix(filter, "pkg.tar.gz");
    gtk_file_filter_add_suffix(filter, "pkg.tar.xz");
    gtk_file_filter_add_suffix(filter, "pkg.tar.zst");
    GListStore *filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
    g_list_store_append(filters, filter);
    gtk_file_dialog_set_filters(dialog, G_LIST_MODEL(filters));
    gtk_file_dialog_open(dialog, GTK_WINDOW(app->window), NULL, on_package_selected, app);
    g_object_unref(filters);
    g_object_unref(filter);
    g_object_unref(dialog);
}

static gboolean on_drop(GtkDropTarget *target, const GValue *value, double x, double y, gpointer data) {
    (void)target; (void)x; (void)y;
    GFile *file = g_value_get_object(value);
    char *path = file ? g_file_get_path(file) : NULL;
    if (path) load_package(data, path);
    g_free(path);
    return path != NULL;
}

static void on_open_files(GApplication *application, GFile **files, gint n_files,
                          const char *hint, gpointer data) {
    (void)hint; (void)data;
    App *app = g_object_get_data(G_OBJECT(application), APP_KEY);
    if (!app) {
        activate(GTK_APPLICATION(application), NULL);
        app = g_object_get_data(G_OBJECT(application), APP_KEY);
    }
    if (app && n_files > 0) {
        char *path = g_file_get_path(files[0]);
        if (path) { load_package(app, path); g_free(path); }
        gtk_window_present(GTK_WINDOW(app->window));
    }
}

static void on_shutdown(GApplication *application, gpointer data) {
    (void)data;
    App *app = g_object_get_data(G_OBJECT(application), APP_KEY);
    if (app) app->closing = TRUE;
    if (app && app->appimage_cancellable) g_cancellable_cancel(app->appimage_cancellable);
    if (app) g_clear_pointer(&app->launch_path, g_free);
}

/* ---------- window ---------- */

static GtkWidget *label_new(const char *text, const char *css_class, int max_chars) {
    GtkWidget *label = gtk_label_new(text);
    gtk_label_set_justify(GTK_LABEL(label), GTK_JUSTIFY_CENTER);
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(label), max_chars);
    gtk_widget_set_halign(label, GTK_ALIGN_CENTER);
    if (css_class) gtk_widget_add_css_class(label, css_class);
    return label;
}

static GtkWidget *spacer(void) {
    GtkWidget *s = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_vexpand(s, TRUE);
    return s;
}

static GtkWidget *page_box(void) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_margin_top(box, 4);
    gtk_widget_set_margin_bottom(box, 24);
    gtk_widget_set_margin_start(box, 28);
    gtk_widget_set_margin_end(box, 28);
    return box;
}

static GtkWidget *pill_button(const char *label, const char *css_class) {
    GtkWidget *b = gtk_button_new_with_label(label);
    gtk_widget_add_css_class(b, "pill");
    if (css_class) gtk_widget_add_css_class(b, css_class);
    gtk_widget_set_hexpand(b, TRUE);
    return b;
}

static void activate(GtkApplication *application, gpointer user_data) {
    (void)user_data;
    App *existing = g_object_get_data(G_OBJECT(application), APP_KEY);
    if (existing) { gtk_window_present(GTK_WINDOW(existing->window)); return; }

    App *app = g_new0(App, 1);
    app->window = adw_application_window_new(application);
    g_signal_connect(app->window, "close-request", G_CALLBACK(on_window_close_request), app);
    gtk_window_set_title(GTK_WINDOW(app->window), "Arcade Installer");
    gtk_window_set_default_size(GTK_WINDOW(app->window), 380, 500);
    gtk_window_set_resizable(GTK_WINDOW(app->window), FALSE);

    AdwToolbarView *toolbar = ADW_TOOLBAR_VIEW(adw_toolbar_view_new());
    AdwHeaderBar *header = ADW_HEADER_BAR(adw_header_bar_new());
    adw_header_bar_set_title_widget(header, gtk_label_new(""));
    adw_header_bar_set_show_title(header, FALSE);
    adw_toolbar_view_set_top_bar_style(toolbar, ADW_TOOLBAR_FLAT);
    adw_toolbar_view_add_top_bar(toolbar, GTK_WIDGET(header));

    app->toasts = adw_toast_overlay_new();
    app->stack = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(app->stack), GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    adw_toast_overlay_set_child(ADW_TOAST_OVERLAY(app->toasts), app->stack);
    adw_toolbar_view_set_content(toolbar, app->toasts);
    adw_application_window_set_content(ADW_APPLICATION_WINDOW(app->window), GTK_WIDGET(toolbar));

    /* Empty page */
    GtkWidget *empty = page_box();
    gtk_box_append(GTK_BOX(empty), spacer());
    GtkWidget *empty_icon_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(empty_icon_box, "launch-logo");
    gtk_widget_set_halign(empty_icon_box, GTK_ALIGN_CENTER);
    GtkWidget *empty_icon = gtk_image_new_from_file("/usr/local/share/icons/hicolor/256x256/apps/arcade-installer.png");
    if (!gtk_image_get_paintable(GTK_IMAGE(empty_icon)))
        gtk_image_set_from_file(GTK_IMAGE(empty_icon), "assets/arcade-installer.png");
    gtk_image_set_pixel_size(GTK_IMAGE(empty_icon), 72);
    gtk_widget_set_hexpand(empty_icon, TRUE);
    gtk_widget_set_vexpand(empty_icon, TRUE);
    gtk_box_append(GTK_BOX(empty_icon_box), empty_icon);
    gtk_box_append(GTK_BOX(empty), empty_icon_box);
    GtkWidget *empty_title = label_new("Install an App", "app-name", 30);
    gtk_widget_set_margin_top(empty_title, 22);
    gtk_box_append(GTK_BOX(empty), empty_title);
    GtkWidget *empty_sub = label_new("Choose a .deb, .rpm, AppImage, or native Arch package to get started.", "dim-label", 30);
    gtk_widget_set_margin_top(empty_sub, 8);
    gtk_box_append(GTK_BOX(empty), empty_sub);
    GtkWidget *version = label_new("Arcade Installer " APP_VERSION, "caption", 30);
    gtk_widget_add_css_class(version, "dim-label");
    gtk_widget_set_margin_top(version, 8);
    gtk_box_append(GTK_BOX(empty), version);
    gtk_box_append(GTK_BOX(empty), spacer());
    GtkWidget *choose = pill_button("Choose Package…", "suggested-action");
    g_signal_connect(choose, "clicked", G_CALLBACK(on_open_package), app);
    gtk_box_append(GTK_BOX(empty), choose);
    gtk_stack_add_named(GTK_STACK(app->stack), empty, "empty");

    /* Loading page */
    GtkWidget *loading = page_box();
    gtk_box_append(GTK_BOX(loading), spacer());
    app->loading_spinner = gtk_spinner_new();
    gtk_widget_set_size_request(app->loading_spinner, 32, 32);
    gtk_widget_set_halign(app->loading_spinner, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(loading), app->loading_spinner);
    app->loading_label = label_new("Reading package…", "dim-label", 30);
    gtk_widget_set_margin_top(app->loading_label, 14);
    gtk_box_append(GTK_BOX(loading), app->loading_label);
    gtk_box_append(GTK_BOX(loading), spacer());
    gtk_stack_add_named(GTK_STACK(app->stack), loading, "loading");

    /* Package page */
    GtkWidget *page = page_box();
    gtk_box_append(GTK_BOX(page), spacer());

    app->icon_fallback = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(app->icon_fallback, "icon-fallback");
    gtk_widget_set_halign(app->icon_fallback, GTK_ALIGN_CENTER);
    GtkWidget *fallback_glyph = gtk_image_new_from_icon_name("package-x-generic-symbolic");
    gtk_image_set_pixel_size(GTK_IMAGE(fallback_glyph), 44);
    gtk_widget_set_hexpand(fallback_glyph, TRUE);
    gtk_widget_set_vexpand(fallback_glyph, TRUE);
    gtk_box_append(GTK_BOX(app->icon_fallback), fallback_glyph);
    gtk_box_append(GTK_BOX(page), app->icon_fallback);

    app->name = label_new("", "app-name", 26);
    gtk_widget_set_margin_top(app->name, 22);
    gtk_box_append(GTK_BOX(page), app->name);
    app->publisher = label_new("", "heading", 34);
    gtk_widget_add_css_class(app->publisher, "dim-label");
    gtk_widget_set_margin_top(app->publisher, 4);
    gtk_box_append(GTK_BOX(page), app->publisher);
    app->meta = label_new("", "caption", 34);
    gtk_widget_add_css_class(app->meta, "dim-label");
    gtk_widget_set_margin_top(app->meta, 2);
    gtk_box_append(GTK_BOX(page), app->meta);
    app->description = label_new("", NULL, 36);
    gtk_label_set_lines(GTK_LABEL(app->description), 3);
    gtk_label_set_ellipsize(GTK_LABEL(app->description), PANGO_ELLIPSIZE_END);
    gtk_widget_set_margin_top(app->description, 18);
    gtk_box_append(GTK_BOX(page), app->description);
    gtk_box_append(GTK_BOX(page), spacer());

    app->status_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_halign(app->status_box, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_bottom(app->status_box, 16);
    app->status_spinner = gtk_progress_bar_new();
    gtk_widget_set_size_request(app->status_spinner, 220, 8);
    gtk_box_append(GTK_BOX(app->status_box), app->status_spinner);
    app->status = label_new("", "dim-label", 38);
    gtk_widget_set_margin_top(app->status, 2);
    gtk_label_set_lines(GTK_LABEL(app->status), 2);
    gtk_label_set_ellipsize(GTK_LABEL(app->status), PANGO_ELLIPSIZE_END);
    gtk_box_append(GTK_BOX(app->status_box), app->status);
    app->log_button = gtk_button_new_with_label("View Log");
    gtk_widget_add_css_class(app->log_button, "flat");
    gtk_widget_set_halign(app->log_button, GTK_ALIGN_CENTER);
    gtk_widget_set_visible(app->log_button, FALSE);
    g_signal_connect(app->log_button, "clicked", G_CALLBACK(show_install_log), app);
    gtk_box_append(GTK_BOX(app->status_box), app->log_button);
    gtk_widget_set_visible(app->status_box, FALSE);
    gtk_box_append(GTK_BOX(page), app->status_box);

    GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_box_set_homogeneous(GTK_BOX(buttons), TRUE);
    app->cancel = pill_button("Cancel", "cancel-pill");
    g_signal_connect(app->cancel, "clicked", G_CALLBACK(on_cancel), app);
    gtk_box_append(GTK_BOX(buttons), app->cancel);
    app->install = pill_button("Install", "suggested-action");
    g_signal_connect(app->install, "clicked", G_CALLBACK(on_install), app);
    gtk_box_append(GTK_BOX(buttons), app->install);
    gtk_box_append(GTK_BOX(page), buttons);
    gtk_stack_add_named(GTK_STACK(app->stack), page, "package");

    gtk_stack_set_visible_child_name(GTK_STACK(app->stack), "empty");

    GtkDropTarget *drop = gtk_drop_target_new(G_TYPE_FILE, GDK_ACTION_COPY);
    g_signal_connect(drop, "drop", G_CALLBACK(on_drop), app);
    gtk_widget_add_controller(app->window, GTK_EVENT_CONTROLLER(drop));

    GtkCssProvider *provider = gtk_css_provider_new();
    gtk_css_provider_load_from_string(provider,
        "label.app-name { font-size: 24px; font-weight: 700; }"
        "box.icon-fallback { min-width: 96px; min-height: 96px; border-radius: 22px;"
        "  background-color: alpha(@accent_bg_color, 0.16); color: @accent_color; }"
        "box.launch-logo { min-width: 96px; min-height: 96px; }"
        "button.cancel-pill { background-color: #c01c28; color: white; border-color: transparent; }"
        "button.cancel-pill:hover { background-color: #a4151e; }");
    gtk_style_context_add_provider_for_display(gdk_display_get_default(),
        GTK_STYLE_PROVIDER(provider), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(provider);

    g_object_set_data(G_OBJECT(application), APP_KEY, app);
    gtk_window_present(GTK_WINDOW(app->window));
}

int main(int argc, char **argv) {
    AdwApplication *application = adw_application_new("com.arcade.Installer", G_APPLICATION_HANDLES_OPEN);
    g_signal_connect(application, "activate", G_CALLBACK(activate), NULL);
    g_signal_connect(application, "open", G_CALLBACK(on_open_files), NULL);
    g_signal_connect(application, "shutdown", G_CALLBACK(on_shutdown), NULL);
    int status = g_application_run(G_APPLICATION(application), argc, argv);
    g_object_unref(application);
    return status;
}
