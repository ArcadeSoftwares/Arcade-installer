#include <gtk/gtk.h>
#include <adwaita.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <gio/gdesktopappinfo.h>
#include <glib/gstdio.h>
#include <string.h>

#define APP_KEY "arcade-installer-app"
#define APP_VERSION "1.0.0"

typedef struct {
    GtkWidget *window, *toasts, *stack;
    GtkWidget *icon, *icon_fallback;
    GtkWidget *name, *publisher, *meta, *description;
    GtkWidget *loading_spinner, *loading_label;
    GtkWidget *status_box, *status_spinner, *status;
    GtkWidget *cancel, *install, *log_button;
    GtkWidget *log_window;
    GtkTextBuffer *log_buffer;
    GAppInfo *launch_app_info;
    char *package_path, *pending_path, *icon_dir;
    GString *installer_output;
    guint log_escape_state;
    gboolean log_last_was_cr;
    guint progress_timeout_id;
    gboolean progress_has_report;
    gint progress_reported, progress_estimate;
    gint64 progress_reported_at, progress_estimate_at;
    gboolean package_is_deb, package_is_rpm, package_is_arch, package_is_tarball, pending_is_deb, pending_is_rpm, pending_is_arch, pending_is_tarball, installed, asked_tools, debtap_initialized;
    guint generation;
    GSubprocess *installer;
} App;

typedef struct { char *path; gboolean is_deb, is_rpm, is_arch, is_tarball; guint generation; } LoadJob;

typedef struct {
    char *name, *version, *publisher, *description, *icon_path, *desktop_path, *tmpdir;
    goffset size;
} PkgInfo;

static void activate(GtkApplication *application, gpointer user_data);
static void load_package(App *app, const char *path);
static void start_inspection(App *app);
static void on_install(GtkButton *button, gpointer data);
static void debtap_update_done(GObject *source, GAsyncResult *result, gpointer data);

/* ---------- small helpers ---------- */

static gboolean has_program(const char *name) {
    char *p = g_find_program_in_path(name);
    gboolean found = p != NULL;
    g_free(p);
    return found;
}

static gboolean debtap_cache_ready(void) {
    gboolean pkgfile_db = FALSE;
    GDir *dir = g_dir_open("/var/cache/pkgfile", 0, NULL);
    if (dir) {
        const char *entry;
        while ((entry = g_dir_read_name(dir))) {
            if (g_str_has_suffix(entry, ".files") || strstr(entry, ".files.")) {
                pkgfile_db = TRUE;
                break;
            }
        }
        g_dir_close(dir);
    }
    const char *required[] = {
        "/var/cache/debtap/debian-main-packages-files",
        "/var/cache/debtap/debian-non-free-packages-files",
        "/var/cache/debtap/debian-contrib-packages-files",
        "/var/cache/debtap/ubuntu-packages-files",
        "/var/cache/debtap/extended-base-packages-list",
        "/var/cache/debtap/aur-packages",
        "/var/cache/debtap/virtual-packages",
        NULL
    };
    if (!pkgfile_db) return FALSE;
    for (guint i = 0; required[i]; i++)
        if (!g_file_test(required[i], G_FILE_TEST_IS_REGULAR)) return FALSE;
    return TRUE;
}

static char *nonempty(char *s) {
    if (s && !*s) { g_free(s); return NULL; }
    return s;
}

static void remove_tree(const char *path) {
    GDir *dir = g_dir_open(path, 0, NULL);
    if (dir) {
        const char *entry;
        while ((entry = g_dir_read_name(dir))) {
            char *child = g_build_filename(path, entry, NULL);
            if (g_file_test(child, G_FILE_TEST_IS_DIR) && !g_file_test(child, G_FILE_TEST_IS_SYMLINK))
                remove_tree(child);
            else
                g_remove(child);
            g_free(child);
        }
        g_dir_close(dir);
    }
    g_rmdir(path);
}

static void collect_files(const char *dir, GPtrArray *out) {
    GDir *d = g_dir_open(dir, 0, NULL);
    if (!d) return;
    const char *entry;
    while ((entry = g_dir_read_name(d))) {
        char *p = g_build_filename(dir, entry, NULL);
        if (g_file_test(p, G_FILE_TEST_IS_SYMLINK)) g_free(p);
        else if (g_file_test(p, G_FILE_TEST_IS_DIR)) { collect_files(p, out); g_free(p); }
        else g_ptr_array_add(out, p);
    }
    g_dir_close(d);
}

static char *run_capture(char **argv) {
    char *out = NULL;
    int status = 0;
    if (!g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL,
                      NULL, NULL, &out, NULL, &status, NULL) ||
        !g_spawn_check_wait_status(status, NULL)) {
        g_free(out);
        return NULL;
    }
    if (!out) return NULL;
    char *valid = g_utf8_make_valid(out, -1);
    g_free(out);
    g_strstrip(valid);
    return valid;
}

static void run_script(const char *script, const char *a, const char *b) {
    char *argv[] = { "sh", "-c", (char *)script, "sh", (char *)a, (char *)b, NULL };
    g_spawn_sync(NULL, argv, NULL,
                 G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                 NULL, NULL, NULL, NULL, NULL, NULL);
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

static const char *DEB_ASSETS =
    "tx() { tar -x -C \"$2\" --no-same-owner --no-same-permissions --wildcards "
    "'*usr/share/icons/*' '*usr/share/pixmaps/*' '*usr/share/applications/*.desktop' 2>/dev/null; }\n"
    "if command -v dpkg-deb >/dev/null 2>&1; then dpkg-deb --fsys-tarfile \"$1\" 2>/dev/null | tx \"$@\"; fi\n"
    "if [ -z \"$(ls -A \"$2\" 2>/dev/null)\" ]; then\n"
    "  for m in data.tar.zst data.tar.xz data.tar.gz data.tar; do\n"
    "    ar p \"$1\" $m 2>/dev/null | tx \"$@\" && break\n"
    "  done\n"
    "fi\n"
    "chmod -R u+rwX \"$2\" 2>/dev/null\n"
    "exit 0\n";

static const char *RPM_ASSETS =
    "cd \"$2\" || exit 0\n"
    "rpm2cpio \"$1\" 2>/dev/null | cpio -idm --quiet --no-absolute-filenames "
    "'*usr/share/icons/*' '*usr/share/pixmaps/*' '*usr/share/applications/*.desktop' 2>/dev/null\n"
    "chmod -R u+rwX \"$2\" 2>/dev/null\n"
    "exit 0\n";

static const char *ARCHIVE_ASSETS =
    "case \"$1\" in\n"
    "  *.tar.zst|*.pkg.tar.zst) tar --zstd -xf \"$1\" -C \"$2\" --no-same-owner --no-same-permissions --wildcards '*usr/share/icons/*' '*usr/share/pixmaps/*' '*usr/share/applications/*.desktop' 2>/dev/null ;;\n"
    "  *.tar.xz|*.pkg.tar.xz) tar -xJf \"$1\" -C \"$2\" --no-same-owner --no-same-permissions --wildcards '*usr/share/icons/*' '*usr/share/pixmaps/*' '*usr/share/applications/*.desktop' 2>/dev/null ;;\n"
    "  *.tar.gz|*.tgz) tar -xzf \"$1\" -C \"$2\" --no-same-owner --no-same-permissions --wildcards '*usr/share/icons/*' '*usr/share/pixmaps/*' '*usr/share/applications/*.desktop' 2>/dev/null ;;\n"
    "  *.tar) tar -xf \"$1\" -C \"$2\" --no-same-owner --no-same-permissions --wildcards '*usr/share/icons/*' '*usr/share/pixmaps/*' '*usr/share/applications/*.desktop' 2>/dev/null ;;\n"
    "esac\n"
    "chmod -R u+rwX \"$2\" 2>/dev/null\n"
    "exit 0\n";

static void read_desktop(GPtrArray *files, char **name, char **icon, char **desktop_path) {
    for (guint i = 0; i < files->len; i++) {
        const char *p = g_ptr_array_index(files, i);
        if (!g_str_has_suffix(p, ".desktop")) continue;
        GKeyFile *kf = g_key_file_new();
        if (g_key_file_load_from_file(kf, p, G_KEY_FILE_NONE, NULL)) {
            char *n = g_key_file_get_string(kf, "Desktop Entry", "Name", NULL);
            char *type = g_key_file_get_string(kf, "Desktop Entry", "Type", NULL);
            char *exec = g_key_file_get_string(kf, "Desktop Entry", "Exec", NULL);
            gboolean dbus_activatable = g_key_file_get_boolean(kf, "Desktop Entry", "DBusActivatable", NULL);
            gboolean hidden = g_key_file_get_boolean(kf, "Desktop Entry", "Hidden", NULL) ||
                              g_key_file_get_boolean(kf, "Desktop Entry", "NoDisplay", NULL);
            gboolean is_application = !type || g_str_equal(type, "Application");
            gboolean launchable = (exec && *exec) || dbus_activatable;
            if (n && *n && is_application && launchable && !hidden) {
                *name = n;
                *icon = g_key_file_get_string(kf, "Desktop Entry", "Icon", NULL);
                *desktop_path = g_strdup(p);
                g_free(type);
                g_free(exec);
                g_key_file_free(kf);
                return;
            }
            g_free(n);
            g_free(type);
            g_free(exec);
        }
        g_key_file_free(kf);
    }
}

static int icon_size_from_path(const char *p) {
    if (strstr(p, "/scalable/")) return 256;
    const char *s = p;
    while ((s = strchr(s, '/'))) {
        s++;
        int w = 0, h = 0;
        if (sscanf(s, "%dx%d/", &w, &h) == 2 && w > 0 && w == h) return w > 512 ? 256 : w;
    }
    return 64;
}

static char *pick_icon(GPtrArray *files, const char *wanted_raw) {
    char *wanted = NULL;
    if (wanted_raw && *wanted_raw) {
        wanted = g_path_get_basename(wanted_raw);
        char *dot = strrchr(wanted, '.');
        if (dot && (!g_ascii_strcasecmp(dot, ".png") || !g_ascii_strcasecmp(dot, ".svg") ||
                    !g_ascii_strcasecmp(dot, ".xpm"))) *dot = '\0';
    }
    const char *best = NULL;
    long best_score = -1;
    for (guint i = 0; i < files->len; i++) {
        const char *p = g_ptr_array_index(files, i);
        const char *ext = strrchr(p, '.');
        if (!ext) continue;
        gboolean png = !g_ascii_strcasecmp(ext, ".png");
        gboolean svg = !g_ascii_strcasecmp(ext, ".svg");
        if (!png && !svg) continue;
        if (!strstr(p, "/icons/") && !strstr(p, "/pixmaps/")) continue;

        char *base = g_path_get_basename(p);
        char *bdot = strrchr(base, '.');
        if (bdot) *bdot = '\0';
        gboolean match = wanted && g_str_equal(base, wanted);
        g_free(base);
        if (!match && !strstr(p, "/apps/") && !strstr(p, "/pixmaps/")) continue;

        long score = (match ? 1000000 : 0) + (png ? 100000 : 0) + icon_size_from_path(p);
        if (score > best_score) { best_score = score; best = p; }
    }
    char *result = best && gdk_pixbuf_get_file_info(best, NULL, NULL) ? g_strdup(best) : NULL;
    g_free(wanted);
    return result;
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
    g_free(i->description); g_free(i->icon_path); g_free(i->desktop_path);
    if (i->tmpdir) { remove_tree(i->tmpdir); g_free(i->tmpdir); }
    g_free(i);
}

static PkgInfo *inspect_package(const char *path, gboolean is_deb, gboolean is_rpm,
                                gboolean is_arch, gboolean is_tarball) {
    PkgInfo *info = g_new0(PkgInfo, 1);
    char *maintainer = NULL, *homepage = NULL, *desktop_name = NULL, *icon_name = NULL;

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

    info->tmpdir = g_dir_make_tmp("arcade-installer-XXXXXX", NULL);
    if (info->tmpdir) {
        if (is_deb) run_script(DEB_ASSETS, path, info->tmpdir);
        else if (is_rpm) run_script(RPM_ASSETS, path, info->tmpdir);
        else if (is_arch || is_tarball) run_script(ARCHIVE_ASSETS, path, info->tmpdir);
        GPtrArray *files = g_ptr_array_new_with_free_func(g_free);
        collect_files(info->tmpdir, files);
        read_desktop(files, &desktop_name, &icon_name, &info->desktop_path);
        info->icon_path = pick_icon(files, icon_name);
        g_ptr_array_free(files, TRUE);
    }

    if (is_arch && !info->name) info->name = fallback_name(path);
    if (desktop_name) {
        g_free(info->name);
        info->name = desktop_name;
        desktop_name = NULL;
    } else if (info->name) {
        char *pretty = pretty_name(info->name);
        g_free(info->name);
        info->name = pretty;
    } else {
        info->name = fallback_name(path);
    }
    if (!info->publisher && homepage) info->publisher = url_host(homepage);

    g_free(maintainer); g_free(homepage); g_free(desktop_name); g_free(icon_name);
    return info;
}

static void inspect_thread(GTask *task, gpointer source, gpointer task_data, GCancellable *cancellable) {
    (void)source; (void)cancellable;
    LoadJob *job = task_data;
    g_task_return_pointer(task, inspect_package(job->path, job->is_deb, job->is_rpm,
                                                job->is_arch, job->is_tarball),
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
    if (app->installer_output->len > 32768)
        g_string_erase(app->installer_output, 0, app->installer_output->len - 32768);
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

static const char *find_manager(gboolean is_deb, gboolean is_rpm) {
    if (!has_program("pkexec")) return NULL;
    if (is_deb) return has_program("apt-get") ? "apt-get"
        : (has_program("pacman") ? "pacman" : NULL);
    if (is_rpm && has_program("pacman")) return "pacman";
    if (!is_rpm) return has_program("pacman") ? "pacman" : NULL;
    if (has_program("dnf")) return "dnf";
    if (has_program("zypper")) return "zypper";
    if (has_program("yum")) return "yum";
    return NULL;
}

static void show_package(App *app, const PkgInfo *info) {
    gtk_label_set_text(GTK_LABEL(app->name), info->name);
    gtk_label_set_text(GTK_LABEL(app->publisher),
                       info->publisher ? info->publisher : "Publisher unavailable");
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

    gboolean have_icon = FALSE;
    if (info->icon_path) {
        GFile *f = g_file_new_for_path(info->icon_path);
        GIcon *gicon = g_file_icon_new(f);
        gtk_image_set_from_gicon(GTK_IMAGE(app->icon), gicon);
        gtk_image_set_pixel_size(GTK_IMAGE(app->icon), 96);
        g_object_unref(gicon);
        g_object_unref(f);
        have_icon = TRUE;
    }
    gtk_widget_set_visible(app->icon, have_icon);
    gtk_widget_set_visible(app->icon_fallback, !have_icon);

    app->installed = FALSE;
    gtk_button_set_label(GTK_BUTTON(app->install), "Install");
    gtk_button_set_label(GTK_BUTTON(app->cancel), "Cancel");
    gtk_widget_remove_css_class(app->cancel, "flat");
    gtk_widget_add_css_class(app->cancel, "cancel-pill");
    gtk_widget_set_visible(app->cancel, TRUE);
    gtk_widget_set_sensitive(app->cancel, TRUE);
    gtk_widget_set_sensitive(app->install, TRUE);
    set_status(app, NULL, FALSE, FALSE);

    if (!find_manager(app->package_is_deb, app->package_is_rpm)) {
        gtk_widget_set_sensitive(app->install, FALSE);
        set_status(app, app->package_is_deb
            ? "This system can't install Debian packages."
            : app->package_is_rpm ? "This system can't install RPM packages."
            : "This system can't convert Debian packages for pacman.", FALSE, FALSE);
    }
    show_page(app, "package");
}

static void inspect_done(GObject *source, GAsyncResult *result, gpointer data) {
    (void)source;
    App *app = data;
    LoadJob *job = g_task_get_task_data(G_TASK(result));
    guint generation = job->generation;
    gboolean is_deb = job->is_deb;
    char *path = g_strdup(job->path);
    PkgInfo *info = g_task_propagate_pointer(G_TASK(result), NULL);

    if (generation != app->generation || !info) {
        pkg_info_free(info);
        g_free(path);
        return;
    }
    g_free(app->package_path);
    app->package_path = path;
    app->package_is_deb = is_deb;
    app->package_is_rpm = job->is_rpm;
    app->package_is_arch = job->is_arch;
    app->package_is_tarball = job->is_tarball;

    char *old_dir = app->icon_dir;
    g_clear_object(&app->launch_app_info);
    if (info->desktop_path)
        app->launch_app_info = G_APP_INFO(g_desktop_app_info_new_from_filename(info->desktop_path));
    if (info->icon_path || info->desktop_path) { app->icon_dir = info->tmpdir; info->tmpdir = NULL; }
    else app->icon_dir = NULL;

    show_package(app, info);
    pkg_info_free(info);
    if (old_dir) { remove_tree(old_dir); g_free(old_dir); }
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
    job->is_tarball = app->pending_is_tarball;
    job->generation = app->generation;

    GTask *task = g_task_new(NULL, NULL, inspect_done, app);
    g_task_set_task_data(task, job, (GDestroyNotify)load_job_free);
    g_task_run_in_thread(task, inspect_thread);
    g_object_unref(task);
}

/* ---------- optional inspection tools ---------- */

static void tools_done(GObject *source, GAsyncResult *result, gpointer data) {
    App *app = data;
    g_subprocess_wait_finish(G_SUBPROCESS(source), result, NULL);
    g_clear_object(&app->installer);
    start_inspection(app);
}

static void install_tools(App *app) {
    const char *mgr = has_program("apt-get") ? "apt-get" : has_program("dnf") ? "dnf" :
                      has_program("zypper") ? "zypper" : has_program("pacman") ? "pacman" : NULL;
    if (!mgr || !has_program("pkexec")) { start_inspection(app); return; }

    gboolean pacman = g_str_equal(mgr, "pacman");
    GPtrArray *a = g_ptr_array_new();
    g_ptr_array_add(a, "pkexec");
    if (g_str_equal(mgr, "apt-get")) {
        g_ptr_array_add(a, "env");
        g_ptr_array_add(a, "DEBIAN_FRONTEND=noninteractive");
    }
    g_ptr_array_add(a, (gpointer)mgr);
    if (pacman) { g_ptr_array_add(a, "-S"); g_ptr_array_add(a, "--noconfirm"); }
    else { g_ptr_array_add(a, "install"); g_ptr_array_add(a, "-y"); }
    if (pacman && app->pending_is_deb) {
        const char *tools[] = { "binutils", "tar", "zstd", "xz", "gzip", "bzip2", "lz4", NULL };
        for (guint i = 0; tools[i]; i++) g_ptr_array_add(a, (gpointer)tools[i]);
    } else if (app->pending_is_deb) g_ptr_array_add(a, "dpkg");
    else { g_ptr_array_add(a, pacman ? "rpm-tools" : "rpm"); g_ptr_array_add(a, "cpio"); }
    g_ptr_array_add(a, NULL);
    char **argv = (char **)g_ptr_array_free(a, FALSE);

    GError *error = NULL;
    app->installer = g_subprocess_newv((const char * const *)argv,
        G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE, &error);
    g_free(argv);
    if (!app->installer) {
        g_clear_error(&error);
        start_inspection(app);
        return;
    }
    gtk_label_set_text(GTK_LABEL(app->loading_label), "Installing package tools…");
    show_page(app, "loading");
    g_subprocess_wait_async(app->installer, NULL, tools_done, app);
}

static void tools_response(AdwAlertDialog *dialog, const char *response, gpointer data) {
    (void)dialog;
    App *app = data;
    if (g_str_equal(response, "install")) install_tools(app);
    else start_inspection(app);
}

static void ask_to_install_tools(App *app) {
    AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new("Package tools are missing",
        app->pending_is_deb
            ? "Install dpkg to read this package's name, publisher and icon?"
            : "Install rpm to read this package's name, publisher and icon?"));
    adw_alert_dialog_add_response(dialog, "cancel", "Not Now");
    adw_alert_dialog_add_response(dialog, "install", "Install Tools");
    adw_alert_dialog_set_response_appearance(dialog, "install", ADW_RESPONSE_SUGGESTED);
    adw_alert_dialog_set_default_response(dialog, "install");
    adw_alert_dialog_set_close_response(dialog, "cancel");
    g_signal_connect(dialog, "response", G_CALLBACK(tools_response), app);
    adw_dialog_present(ADW_DIALOG(dialog), app->window);
}

static void load_package(App *app, const char *path) {
    char *lower = g_ascii_strdown(path, -1);
    gboolean deb = g_str_has_suffix(lower, ".deb");
    gboolean rpm = g_str_has_suffix(lower, ".rpm");
    gboolean arch = g_str_has_suffix(lower, ".pkg.tar.xz") || g_str_has_suffix(lower, ".pkg.tar.zst");
    gboolean tarball = !arch && (g_str_has_suffix(lower, ".tar") || g_str_has_suffix(lower, ".tar.gz") ||
        g_str_has_suffix(lower, ".tgz") || g_str_has_suffix(lower, ".tar.xz") || g_str_has_suffix(lower, ".tar.zst"));
    g_free(lower);
    if (!deb && !rpm && !arch && !tarball) {
        toast(app, "Choose a .deb, .rpm or .tar.xz package.");
        return;
    }
    g_free(app->pending_path);
    app->pending_path = g_strdup(path);
    app->pending_is_deb = deb;
    app->pending_is_rpm = rpm;
    app->pending_is_arch = arch;
    app->pending_is_tarball = tarball;

    gboolean missing = (arch || tarball) ? !has_program("pacman") : deb ? !(has_program("dpkg-deb") || has_program("ar")) : !has_program("rpm");
    if (missing && !app->asked_tools) {
        app->asked_tools = TRUE;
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
    gtk_widget_set_sensitive(app->install, TRUE);
    gtk_widget_set_sensitive(app->cancel, TRUE);

    if (success) {
        app->installed = TRUE;
        gtk_button_set_label(GTK_BUTTON(app->cancel), "Done");
        gtk_widget_remove_css_class(app->cancel, "cancel-pill");
        gtk_widget_add_css_class(app->cancel, "flat");
        gtk_button_set_label(GTK_BUTTON(app->install), "Open");
        gtk_widget_set_sensitive(app->install, app->launch_app_info != NULL);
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

static void debtap_install_done(GObject *source, GAsyncResult *result, gpointer data) {
    App *app = data;
    GError *error = NULL;
    char *out = NULL, *err = NULL;
    gboolean communicated = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, &out, &err, &error);
    gboolean ok = communicated && g_subprocess_get_successful(G_SUBPROCESS(source));
    g_clear_object(&app->installer);
    append_installer_log(app, out);
    append_installer_log(app, err);
    if (!ok) {
        char *detail = last_line(err && *err ? err : out);
        set_status(app, detail ? detail : error ? error->message : "Could not install debtap with the AUR helper.", FALSE, TRUE);
        g_free(detail); g_free(out); g_free(err);
        g_clear_error(&error);
        return;
    }
    g_free(out); g_free(err);
    on_install(NULL, app);
}

static void debtap_update_done(GObject *source, GAsyncResult *result, gpointer data) {
    App *app = data;
    GError *error = NULL;
    gboolean ok = g_subprocess_wait_finish(G_SUBPROCESS(source), result, &error) &&
                  g_subprocess_get_successful(G_SUBPROCESS(source));
    g_clear_object(&app->installer);
    if (!ok) {
        if (app->installer_output) {
            g_string_append_printf(app->installer_output, "\nInitialization failed: %s\n",
                                   error ? error->message : "debtap exited with an error");
            if (app->log_buffer) gtk_text_buffer_set_text(app->log_buffer, app->installer_output->str, -1);
        }
        set_status(app, error ? error->message : "Could not initialize debtap.", FALSE, TRUE);
        g_clear_error(&error);
        return;
    }
    app->debtap_initialized = TRUE;
    on_install(NULL, app);
}

static void debtap_log_read(GObject *source, GAsyncResult *result, gpointer data) {
    App *app = data;
    GError *error = NULL;
    GBytes *bytes = g_input_stream_read_bytes_finish(G_INPUT_STREAM(source), result, &error);
    if (!bytes) {
        if (error) {
            if (!app->installer_output) app->installer_output = g_string_new(NULL);
            g_string_append_printf(app->installer_output, "\nRead error: %s", error->message);
            g_clear_error(&error);
        }
        g_subprocess_wait_async(app->installer, NULL, debtap_update_done, app);
        return;
    }
    gsize size = 0;
    const char *data_bytes = g_bytes_get_data(bytes, &size);
    if (size) {
        char *chunk = g_strndup(data_bytes, size);
        append_installer_log(app, chunk);
        g_free(chunk);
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
    gboolean eof = size == 0;
    g_bytes_unref(bytes);
    if (eof) g_subprocess_wait_async(app->installer, NULL, debtap_update_done, app);
    else g_input_stream_read_bytes_async(G_INPUT_STREAM(source), 4096, G_PRIORITY_DEFAULT,
                                         NULL, debtap_log_read, app);
}

static void rpmextract_ready(GObject *source, GAsyncResult *result, gpointer data) {
    App *app = data;
    GError *error = NULL;
    char *out = NULL, *err = NULL;
    gboolean communicated = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result, &out, &err, &error);
    gboolean ok = communicated && g_subprocess_get_successful(G_SUBPROCESS(source));
    g_clear_object(&app->installer);
    append_installer_log(app, out);
    append_installer_log(app, err);
    if (!ok) {
        char *detail = last_line(err && *err ? err : out);
        set_status(app, detail ? detail : error ? error->message : "Could not install rpmextract.", FALSE, TRUE);
        g_free(detail); g_free(out); g_free(err);
        g_clear_error(&error);
        return;
    }
    g_free(out); g_free(err);
    on_install(NULL, app);
}

/* Only overwrite existing package paths that are not owned by pacman. */
static const char *PACMAN_INSTALL_HELPER =
    "install_converted_package() { "
    "local root=\"$1\" package=\"$2\" path relative target; local -a args=(pacman -U --noconfirm); "
    "while IFS= read -r -d '' path; do "
    "relative=\"${path#\"$root\"/}\"; target=\"/$relative\"; "
    "if { [[ -e \"$target\" ]] || [[ -L \"$target\" ]]; } && ! pacman -Qo -- \"$target\" >/dev/null 2>&1; then "
    "args+=(--overwrite \"$target\"); fi; "
    "done < <(find \"$root\" -mindepth 1 \\( -type f -o -type l \\) -print0); "
    "\"${args[@]}\" \"$package\"; }\n";

/* Drop Debian version syntax and map common Electron runtime deps to Arch names. */
static const char *DEBTAP_CONVERT_SCRIPT =
    "set -e; "
    "command -v debtap >/dev/null || { echo 'debtap is missing; install it before retrying.' >&2; exit 1; }; "
    "d=$(mktemp -d); trap 'rm -rf \"$d\"' EXIT; "
    "cp \"$(command -v debtap)\" \"$d/debtap-convert\"; cd \"$d\"; "
    "sed -i '/^if \\[\\[ ! \\$(ls \\/var\\/cache\\/pkgfile/s/.*/if false; then/' ./debtap-convert; "
    "chmod +x ./debtap-convert; "
    "TERM=xterm-256color ./debtap-convert -Q -w -o \"$d\" \"$1\"; "
    "p=$(find \"$d\" -maxdepth 1 -type f -name '*.pkg.tar.*' -print -quit); "
    "test -n \"$p\" || { echo 'debtap did not create an Arch package.' >&2; exit 1; }; "
    "mkdir \"$d/repack\"; tar --zstd -xf \"$p\" -C \"$d/repack\"; "
    "sed -i "
    "-e 's|^depend = gtk$|depend = gtk3|' "
    "-e 's|^depend = gtk[<>=].*$|depend = gtk3|' "
    "-e 's|^depend = libgtk-3-0$|depend = gtk3|' "
    "-e 's|^depend = libusb[-0-9].*$|depend = libusb|' "
    "-e 's|^depend = libx11[-0-9].*$|depend = libx11|' "
    "-e 's|^depend = libxcomposite[-0-9].*$|depend = libxcomposite|' "
    "-e 's|^depend = libxdamage[-0-9].*$|depend = libxdamage|' "
    "-e 's|^depend = nspr[-0-9].*$|depend = nspr|' "
    "-e 's|^depend = nss[-0-9].*$|depend = nss|' \"$d/repack/.PKGINFO\"; "
    "cd \"$d/repack\"; "
    "bsdtar -czf .MTREE --format=mtree --options='!all,use-set,type,uid,gid,mode,time,size,md5,sha256,link' * .PKGINFO .INSTALL 2>/dev/null; "
    "tar --zstd -cf \"$d/fixed.pkg.tar.zst\" --transform='s,^[.]/,,' .; "
    "install_converted_package \"$d/repack\" \"$d/fixed.pkg.tar.zst\"";

static void debtap_dialog_response(AdwAlertDialog *dialog, const char *response, gpointer data) {
    (void)dialog;
    App *app = data;
    if (!g_str_equal(response, "install")) return;
    const char *script = "set -e; pkexec pacman -S --needed --noconfirm git base-devel; d=$(mktemp -d); trap 'rm -rf \"$d\"' EXIT; git clone https://aur.archlinux.org/debtap.git \"$d/debtap\"; cd \"$d/debtap\"; makepkg --nodeps --noconfirm; p=$(find \"$d/debtap\" -maxdepth 1 -type f -name '*.pkg.tar.*' -print -quit); test -n \"$p\"; pkexec pacman -U --noconfirm \"$p\"";
    char *argv[] = { "bash", "-c", (char *)script, NULL };
    GError *error = NULL;
    app->installer = g_subprocess_newv((const char * const *)argv,
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE, &error);
    if (!app->installer) {
        set_status(app, error->message, FALSE, TRUE);
        g_clear_error(&error);
        return;
    }
    set_status(app, "Installing debtap…", TRUE, FALSE);
    g_subprocess_communicate_utf8_async(app->installer, NULL, NULL, debtap_install_done, app);
}

static void on_install(GtkButton *button, gpointer data) {
    (void)button;
    App *app = data;
    if (app->installed) {
        if (app->launch_app_info) {
            GError *error = NULL;
            if (!g_app_info_launch(app->launch_app_info, NULL, NULL, &error)) {
                set_status(app, error ? error->message : "Could not open the installed application.",
                           FALSE, TRUE);
                g_clear_error(&error);
            }
        }
        return;
    }
    if (!app->package_path || app->installer) return;

    const char *mgr = find_manager(app->package_is_deb, app->package_is_rpm);
    if (!mgr) return;

    if (g_str_equal(mgr, "pacman") && app->package_is_rpm &&
        !has_program("rpmextract.sh") && !has_program("rpm2cpio")) {
        char *argv[] = { "pkexec", "env", "TERM=xterm-256color", "pacman", "-S", "--needed", "--noconfirm", "rpm-tools", "cpio", NULL };
        GError *error = NULL;
        app->installer = g_subprocess_newv((const char * const *)argv,
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE, &error);
        if (!app->installer) {
            set_status(app, error->message, FALSE, TRUE);
            g_clear_error(&error);
            return;
        }
        set_status(app, "Installing RPM conversion tools…", TRUE, FALSE);
        g_subprocess_communicate_utf8_async(app->installer, NULL, NULL, rpmextract_ready, app);
        return;
    }

    if (g_str_equal(mgr, "pacman") && app->package_is_deb && has_program("debtap") &&
        !app->debtap_initialized && !debtap_cache_ready()) {
        const char *update_script = "set -e; d=$(mktemp -d); trap 'rm -rf \"$d\"' EXIT; cp \"$(command -v debtap)\" \"$d/debtap\"; sed -i 's/^[[:space:]]*ubuntu_latest_stable_version=.*/            ubuntu_latest_stable_version=noble/' \"$d/debtap\"; chmod +x \"$d/debtap\"; TERM=xterm-256color \"$d/debtap\" -u";
        char *argv[] = { "pkexec", "env", "TERM=xterm-256color", "bash", "-c", (char *)update_script, NULL };
        GError *error = NULL;
        app->installer = g_subprocess_newv((const char * const *)argv,
            G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE, &error);
        if (!app->installer) {
            set_status(app, error->message, FALSE, TRUE);
            g_clear_error(&error);
            return;
        }
        if (app->installer_output) g_string_free(app->installer_output, TRUE);
        app->installer_output = g_string_new(NULL);
        app->log_escape_state = 0;
        app->log_last_was_cr = FALSE;
        set_status(app, "Initializing debtap…", TRUE, FALSE);
        g_input_stream_read_bytes_async(g_subprocess_get_stdout_pipe(app->installer), 4096,
            G_PRIORITY_DEFAULT, NULL, debtap_log_read, app);
        return;
    }
    if (g_str_equal(mgr, "pacman") && app->package_is_deb && debtap_cache_ready())
        app->debtap_initialized = TRUE;

    if (g_str_equal(mgr, "pacman") && app->package_is_deb && !has_program("debtap")) {
        AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new("Install conversion tool?",
            "Arcade Installer will build debtap and use the system password popup to install it. Continue?"));
        adw_alert_dialog_add_response(dialog, "cancel", "Cancel");
        adw_alert_dialog_add_response(dialog, "install", "Install debtap");
        adw_alert_dialog_set_response_appearance(dialog, "install", ADW_RESPONSE_SUGGESTED);
        g_signal_connect(dialog, "response", G_CALLBACK(debtap_dialog_response), app);
        adw_dialog_present(ADW_DIALOG(dialog), app->window);
        return;
    }

    GPtrArray *a = g_ptr_array_new();
    char *owned_script = NULL;
    g_ptr_array_add(a, "pkexec");
    if (app->package_is_arch) {
        g_ptr_array_add(a, "pacman");
        g_ptr_array_add(a, "-U");
        g_ptr_array_add(a, "--noconfirm");
        g_ptr_array_add(a, app->package_path);
    } else if (g_str_equal(mgr, "pacman")) {
        const char *script_body = app->package_is_tarball
            ? "set -e; d=$(mktemp -d); trap 'rm -rf \"$d\"' EXIT; mkdir \"$d/root\"; case \"$1\" in *.tar.gz|*.tgz) tar -xzf \"$1\" -C \"$d/root\";; *.tar.xz) tar -xJf \"$1\" -C \"$d/root\";; *.tar.zst) tar --zstd -xf \"$1\" -C \"$d/root\";; *.tar) tar -xf \"$1\" -C \"$d/root\";; esac; cd \"$d/root\"; n=$(basename \"$1\" | sed -E 's/\\.(tar\\.(gz|xz|zst)|tgz)$//' | tr '[:upper:]' '[:lower:]' | sed 's/[^a-z0-9@._+-]/-/g'); printf 'pkgname = %s\\npkgbase = %s\\npkgver = 1-1\\npkgdesc = converted archive\\nbuilddate = 1\\npackager = Arcade Installer\\nsize = 1\\narch = any\\n' \"$n\" \"$n\" > .PKGINFO; tar --zstd -cf \"$d.pkg.tar.zst\" --transform='s,^[.]/,,' .; install_converted_package \"$d/root\" \"$d.pkg.tar.zst\""
            : app->package_is_rpm
            ? "set -e; d=$(mktemp -d); trap 'rm -rf \"$d\"' EXIT; mkdir \"$d/root\"; if command -v rpmextract.sh >/dev/null; then rpmextract.sh -C \"$d/root\" \"$1\"; else rpm2cpio \"$1\" | (cd \"$d/root\" && cpio -idm --quiet --no-absolute-filenames); fi; n=$(basename \"$1\" .rpm | tr '[:upper:]' '[:lower:]' | sed 's/[^a-z0-9@._+-]/-/g'); cd \"$d/root\"; printf 'pkgname = %s\\npkgbase = %s\\npkgver = 1-1\\npkgdesc = converted RPM package\\nbuilddate = 1\\npackager = Arcade Installer\\nsize = 1\\narch = any\\n' \"$n\" \"$n\" > .PKGINFO; tar --zstd -cf \"$d.pkg.tar.zst\" --transform='s,^[.]/,,' .; install_converted_package \"$d/root\" \"$d.pkg.tar.zst\""
            : DEBTAP_CONVERT_SCRIPT;
        owned_script = g_strconcat(PACMAN_INSTALL_HELPER, script_body, NULL);
        g_ptr_array_add(a, "bash");
        g_ptr_array_add(a, "-c");
        g_ptr_array_add(a, owned_script);
        g_ptr_array_add(a, "sh");
        g_ptr_array_add(a, app->package_path);
    } else if (app->package_is_deb) {
        g_ptr_array_add(a, "env");
        g_ptr_array_add(a, "DEBIAN_FRONTEND=noninteractive");
        g_ptr_array_add(a, (gpointer)mgr);
        g_ptr_array_add(a, "install");
        g_ptr_array_add(a, "-y");
        g_ptr_array_add(a, app->package_path);
    } else {
        g_ptr_array_add(a, (gpointer)mgr);
        g_ptr_array_add(a, "install");
        g_ptr_array_add(a, "-y");
        g_ptr_array_add(a, app->package_path);
    }
    g_ptr_array_add(a, NULL);
    char **argv = (char **)g_ptr_array_free(a, FALSE);

    GError *error = NULL;
    app->installer = g_subprocess_newv((const char * const *)argv,
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_MERGE, &error);
    g_free(argv);
    g_free(owned_script);
    if (!app->installer) {
        set_status(app, error->message, FALSE, TRUE);
        g_clear_error(&error);
        return;
    }
    gtk_widget_set_sensitive(app->install, FALSE);
    gtk_widget_set_sensitive(app->cancel, FALSE);
    if (app->installer_output) g_string_free(app->installer_output, TRUE);
    app->installer_output = g_string_new(NULL);
    app->log_escape_state = 0;
    app->log_last_was_cr = FALSE;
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

static void on_cancel(GtkButton *button, gpointer data) {
    (void)button;
    App *app = data;
    if (app->installer) g_subprocess_force_exit(app->installer);
    gtk_window_close(GTK_WINDOW(app->window));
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
    gtk_file_filter_set_name(filter, "Linux packages (.deb, .rpm, .tar, .tar.gz, .tar.xz, .tar.zst)");
    gtk_file_filter_add_suffix(filter, "deb");
    gtk_file_filter_add_suffix(filter, "rpm");
    gtk_file_filter_add_suffix(filter, "pkg.tar.xz");
    gtk_file_filter_add_suffix(filter, "pkg.tar.zst");
    gtk_file_filter_add_suffix(filter, "tar.xz");
    gtk_file_filter_add_suffix(filter, "tar.gz");
    gtk_file_filter_add_suffix(filter, "tgz");
    gtk_file_filter_add_suffix(filter, "tar.zst");
    gtk_file_filter_add_suffix(filter, "tar");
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
    if (app) g_clear_object(&app->launch_app_info);
    if (app && app->icon_dir) { remove_tree(app->icon_dir); g_clear_pointer(&app->icon_dir, g_free); }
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
    GtkWidget *empty_sub = label_new("Drop a .deb or .rpm package here, or choose one to get started.", "dim-label", 30);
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

    app->icon = gtk_image_new();
    gtk_widget_set_halign(app->icon, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(page), app->icon);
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
