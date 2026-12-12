#include <gtk/gtk.h>
#include <adwaita.h>
#include <sys/utsname.h>
#include <sys/wait.h>

#ifndef ARCADE_ICON_PATH
#define ARCADE_ICON_PATH "assets/arcade-installer.png"
#endif

typedef struct {
    GtkWidget *window;
    GtkWidget *icon;
    GtkWidget *name;
    GtkWidget *publisher;
    GtkWidget *version;
    GtkWidget *progress;
    GtkWidget *status;
    GtkWidget *install;
    char *package_path;
    char *icon_path;
    gboolean package_is_deb;
    GSubprocess *installer;
} App;

static void on_cancel(GtkButton *button, gpointer data) {
    (void)button;
    gtk_window_close(GTK_WINDOW(((App *)data)->window));
}

static void installation_done(GObject *source, GAsyncResult *result, gpointer data) {
    App *app = data;
    char *stdout_text = NULL, *stderr_text = NULL;
    GError *error = NULL;
    gboolean ok = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result,
                                                        &stdout_text, &stderr_text, &error);
    gtk_widget_set_visible(app->progress, FALSE);
    gtk_widget_set_sensitive(app->install, TRUE);
    if (ok && g_subprocess_get_successful(G_SUBPROCESS(source))) {
        gtk_label_set_text(GTK_LABEL(app->status), "Installation completed successfully.");
    } else if (error && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
        gtk_label_set_text(GTK_LABEL(app->status), "Installation cancelled.");
    } else {
        const char *detail = stderr_text && *stderr_text ? stderr_text :
            (error ? error->message : "The package manager reported an error.");
        gtk_label_set_text(GTK_LABEL(app->status), detail);
    }
    g_clear_error(&error); g_free(stdout_text); g_free(stderr_text);
    g_clear_object(&app->installer);
}

static void start_install(App *app) {
    const char *manager = NULL;
    if (app->package_is_deb) {
        if (g_find_program_in_path("apt-get")) manager = "apt-get";
    } else if (g_find_program_in_path("dnf")) manager = "dnf";
    else if (g_find_program_in_path("zypper")) manager = "zypper";
    else if (g_find_program_in_path("yum")) manager = "yum";

    if (!manager || !g_find_program_in_path("pkexec")) {
        gtk_label_set_text(GTK_LABEL(app->status),
            "A native package manager and pkexec are required. Install this package type on its matching Linux distribution.");
        gtk_widget_set_visible(app->status, TRUE);
        return;
    }

    char *args_deb[] = { "pkexec", (char *)manager, "install", "-y", app->package_path, NULL };
    char *args_dnf[] = { "pkexec", (char *)manager, "install", "-y", app->package_path, NULL };
    char *args_zypper[] = { "pkexec", (char *)manager, "install", "-y", app->package_path, NULL };
    char **argv = g_str_equal(manager, "apt-get") ? args_deb :
                  g_str_equal(manager, "zypper") ? args_zypper : args_dnf;
    GError *error = NULL;
    app->installer = g_subprocess_newv((const char * const *)argv,
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, &error);
    if (!app->installer) {
        gtk_label_set_text(GTK_LABEL(app->status), error->message);
        gtk_widget_set_visible(app->status, TRUE);
        g_clear_error(&error);
        return;
    }
    gtk_widget_set_sensitive(app->install, FALSE);
    gtk_widget_set_visible(app->progress, TRUE);
    gtk_widget_set_visible(app->status, TRUE);
    gtk_label_set_text(GTK_LABEL(app->status), "Authenticating and installing package dependencies…");
    g_subprocess_communicate_utf8_async(app->installer, NULL, NULL, installation_done, app);
}

static void install_confirmation(AdwAlertDialog *dialog, const char *response, gpointer data) {
    App *app = data;
    if (g_str_equal(response, "install")) start_install(app);
    adw_dialog_close(ADW_DIALOG(dialog));
}

static void on_install(GtkButton *button, gpointer data) {
    (void)button;
    App *app = data;
    AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new("Install this package?",
        "Your system package manager will install this package and resolve its dependencies. You may be asked to authenticate."));
    adw_alert_dialog_add_response(dialog, "cancel", "Cancel");
    adw_alert_dialog_add_response(dialog, "install", "Install");
    adw_alert_dialog_set_response_appearance(dialog, "install", ADW_RESPONSE_SUGGESTED);
    adw_alert_dialog_set_default_response(dialog, "install");
    adw_alert_dialog_set_close_response(dialog, "cancel");
    g_signal_connect(dialog, "response", G_CALLBACK(install_confirmation), app);
    adw_dialog_present(ADW_DIALOG(dialog), GTK_WIDGET(app->window));
}

static char *run_query(char **argv) {
    char *out = NULL;
    int status = 0;
    if (!g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL,
                      &out, NULL, &status, NULL) || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        g_free(out);
        return NULL;
    }
    char *valid = g_utf8_make_valid(out, -1);
    g_free(out);
    g_strstrip(valid);
    return valid;
}

static char *extract_package_icon(const char *path, gboolean is_deb) {
    char *template = g_build_filename(g_get_tmp_dir(), "arcade-package-XXXXXX", NULL);
    if (!g_mkdtemp(template)) { g_free(template); return NULL; }
    char *quoted_path = g_shell_quote(path);
    char *quoted_dir = g_shell_quote(template);
    char *command = is_deb
        ? g_strdup_printf("dpkg-deb -x %s %s", quoted_path, quoted_dir)
        : g_strdup_printf("rpm2cpio %s | (cd %s && cpio -idm --quiet)", quoted_path, quoted_dir);
    int exit_status = 0;
    g_spawn_command_line_sync(command, NULL, NULL, &exit_status, NULL);
    g_free(command); g_free(quoted_path); g_free(quoted_dir);
    if (exit_status != 0) { g_free(template); return NULL; }

    char *found = NULL;
    GQueue dirs = G_QUEUE_INIT;
    g_queue_push_tail(&dirs, g_strdup(template));
    while (!g_queue_is_empty(&dirs) && !found) {
        char *dir = g_queue_pop_head(&dirs);
        GDir *scan = g_dir_open(dir, 0, NULL);
        const char *entry;
        while (scan && (entry = g_dir_read_name(scan))) {
            char *item = g_build_filename(dir, entry, NULL);
            if (g_file_test(item, G_FILE_TEST_IS_DIR)) {
                g_queue_push_tail(&dirs, item);
                continue;
            }
            char *lower = g_ascii_strdown(entry, -1);
            gboolean image = g_str_has_suffix(lower, ".png") ||
                g_str_has_suffix(lower, ".svg") || g_str_has_suffix(lower, ".xpm");
            gboolean likely_icon = strstr(lower, "icon") || strstr(lower, "logo");
            if (image && (likely_icon || !found)) {
                g_free(found);
                found = g_strdup(item);
                if (likely_icon) { g_free(lower); g_free(item); break; }
            }
            g_free(lower); g_free(item);
        }
        if (scan) g_dir_close(scan);
        g_free(dir);
    }
    while (!g_queue_is_empty(&dirs)) g_free(g_queue_pop_head(&dirs));
    if (found) {
        g_free(template);
        return found;
    }
    g_free(template);
    return NULL;
}

static void load_package(App *app, const char *path);

static void inspector_tools_done(GObject *source, GAsyncResult *result, gpointer data) {
    App *app = data;
    char *out = NULL, *err_text = NULL;
    GError *error = NULL;
    gboolean done = g_subprocess_communicate_utf8_finish(G_SUBPROCESS(source), result,
                                                          &out, &err_text, &error);
    gboolean success = done && g_subprocess_get_successful(G_SUBPROCESS(source));
    g_clear_object(&app->installer);
    gtk_widget_set_visible(app->progress, FALSE);
    if (success && app->package_path) load_package(app, app->package_path);
    else {
        gtk_label_set_text(GTK_LABEL(app->status), err_text && *err_text ? err_text :
            (error ? error->message : "Could not install the package inspection tools."));
        gtk_widget_set_visible(app->status, TRUE);
    }
    g_free(out); g_free(err_text); g_clear_error(&error);
}

static void install_inspector_tools(App *app) {
    const char *manager = g_find_program_in_path("apt-get") ? "apt-get" :
        g_find_program_in_path("dnf") ? "dnf" :
        g_find_program_in_path("zypper") ? "zypper" :
        g_find_program_in_path("pacman") ? "pacman" : NULL;
    if (!manager || !g_find_program_in_path("pkexec")) {
        gtk_label_set_text(GTK_LABEL(app->status), "Install dpkg/rpm inspection tools using your system package manager.");
        gtk_widget_set_visible(app->status, TRUE);
        return;
    }
    char *apt_deb[] = { "pkexec", (char *)manager, "install", "-y", "dpkg", NULL };
    char *rpm_tools[] = { "pkexec", (char *)manager, "install", "-y", "rpm2cpio", "cpio", NULL };
    char *pacman_deb[] = { "pkexec", "pacman", "-S", "--noconfirm", "dpkg", NULL };
    char *pacman_rpm[] = { "pkexec", "pacman", "-S", "--noconfirm", "rpm-tools", "cpio", NULL };
    char **argv = g_str_equal(manager, "pacman")
        ? (app->package_is_deb ? pacman_deb : pacman_rpm)
        : (app->package_is_deb ? apt_deb : rpm_tools);
    GError *error = NULL;
    app->installer = g_subprocess_newv((const char * const *)argv,
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, &error);
    if (!app->installer) {
        gtk_label_set_text(GTK_LABEL(app->status), error->message);
        gtk_widget_set_visible(app->status, TRUE);
        g_clear_error(&error);
        return;
    }
    gtk_widget_set_visible(app->progress, TRUE);
    gtk_widget_set_visible(app->status, TRUE);
    gtk_label_set_text(GTK_LABEL(app->status), "Requesting permission to install package tools…");
    g_subprocess_communicate_utf8_async(app->installer, NULL, NULL, inspector_tools_done, app);
}

static void inspector_tools_response(AdwAlertDialog *dialog, const char *response, gpointer data) {
    if (g_str_equal(response, "install")) install_inspector_tools(data);
    adw_dialog_close(ADW_DIALOG(dialog));
}

static void ask_to_install_tools(App *app) {
    const char *body = app->package_is_deb
        ? "dpkg-deb is missing. Install the package inspection tool to read the package name, version, and icon?"
        : "rpm2cpio or cpio is missing. Install the package inspection tools to read the package icon?";
    AdwAlertDialog *dialog = ADW_ALERT_DIALOG(adw_alert_dialog_new("Package tools are missing", body));
    adw_alert_dialog_add_response(dialog, "cancel", "Not now");
    adw_alert_dialog_add_response(dialog, "install", "Install tools");
    adw_alert_dialog_set_response_appearance(dialog, "install", ADW_RESPONSE_SUGGESTED);
    adw_alert_dialog_set_default_response(dialog, "install");
    adw_alert_dialog_set_close_response(dialog, "cancel");
    g_signal_connect(dialog, "response", G_CALLBACK(inspector_tools_response), app);
    adw_dialog_present(ADW_DIALOG(dialog), GTK_WIDGET(app->window));
}

static void load_package(App *app, const char *path) {
    gboolean is_deb = g_str_has_suffix(path, ".deb");
    gboolean is_rpm = g_str_has_suffix(path, ".rpm");
    if (!is_deb && !is_rpm) {
        gtk_label_set_text(GTK_LABEL(app->status), "Choose a .deb or .rpm package.");
        gtk_widget_set_visible(app->status, TRUE);
        return;
    }

    g_free(app->package_path); app->package_path = g_strdup(path);
    app->package_is_deb = is_deb;
    gboolean tools_missing = is_deb ? !g_find_program_in_path("dpkg-deb") :
        (!g_find_program_in_path("rpm2cpio") || !g_find_program_in_path("cpio"));
    if (tools_missing) {
        ask_to_install_tools(app);
        return;
    }

    char *name = NULL, *version = NULL, *publisher = NULL;
    if (is_deb) {
        char *args[] = { "dpkg-deb", "-f", (char *)path, "Package", "Version", "Maintainer", NULL };
        char *metadata = run_query(args);
        if (metadata) {
            char **lines = g_strsplit(metadata, "\n", 3);
            name = g_strdup(lines[0]); version = g_strdup(lines[1]); publisher = g_strdup(lines[2]);
            g_strfreev(lines); g_free(metadata);
        }
    } else {
        char *args[] = { "rpm", "-qp", "--qf", "%{NAME}\n%{VERSION}-%{RELEASE}\n%{VENDOR}", (char *)path, NULL };
        char *metadata = run_query(args);
        if (metadata) {
            char **lines = g_strsplit(metadata, "\n", 3);
            name = g_strdup(lines[0]); version = g_strdup(lines[1]); publisher = g_strdup(lines[2]);
            g_strfreev(lines); g_free(metadata);
        }
    }
    if (!name || !*name) {
        g_free(app->package_path); app->package_path = g_strdup(path);
        app->package_is_deb = is_deb;
        gtk_label_set_text(GTK_LABEL(app->name), "Unknown application");
        gtk_label_set_text(GTK_LABEL(app->publisher), "Package details could not be read");
        gtk_label_set_text(GTK_LABEL(app->version), is_deb ? "Debian package" : "RPM package");
        gtk_picture_set_filename(GTK_PICTURE(app->icon), ARCADE_ICON_PATH);
        gtk_widget_set_sensitive(app->install, TRUE);
        gtk_label_set_text(GTK_LABEL(app->status), "Package selected. The package manager will check its dependencies.");
        gtk_widget_set_visible(app->status, TRUE);
        g_free(name); g_free(version); g_free(publisher);
        return;
    }

    g_free(app->package_path); app->package_path = g_strdup(path);
    app->package_is_deb = is_deb;
    g_free(app->icon_path); app->icon_path = extract_package_icon(path, is_deb);
    if (app->icon_path)
        gtk_picture_set_filename(GTK_PICTURE(app->icon), app->icon_path);
    else
        gtk_picture_set_filename(GTK_PICTURE(app->icon), ARCADE_ICON_PATH);
    gtk_label_set_text(GTK_LABEL(app->name), name);
    gtk_label_set_text(GTK_LABEL(app->publisher), publisher && *publisher ? publisher : "Unknown publisher");
    gtk_label_set_text(GTK_LABEL(app->version), version && *version ? version : "Version unknown");
    gtk_label_set_text(GTK_LABEL(app->status), "Package details loaded. Ready to install.");
    gtk_widget_set_visible(app->status, TRUE);
    gtk_widget_set_sensitive(app->install, TRUE);
    g_free(name); g_free(version); g_free(publisher);
}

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
    gtk_file_dialog_set_title(dialog, "Open a package");
    GtkFileFilter *filter = gtk_file_filter_new();
    gtk_file_filter_set_name(filter, "Linux packages (.deb, .rpm)");
    gtk_file_filter_add_suffix(filter, "deb");
    gtk_file_filter_add_suffix(filter, "rpm");
    GListStore *filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
    g_list_store_append(filters, filter);
    gtk_file_dialog_set_filters(dialog, G_LIST_MODEL(filters));
    gtk_file_dialog_open(dialog, GTK_WINDOW(app->window), NULL, on_package_selected, app);
    g_object_unref(filters); g_object_unref(filter); g_object_unref(dialog);
}

static void activate(GtkApplication *application, gpointer user_data);

static void on_open_files(GtkApplication *application, GFile **files, gint n_files,
                          const char *hint, gpointer data) {
    (void)application; (void)hint; (void)data;
    App *app = g_object_get_data(G_OBJECT(application), "arcade-installer-app");
    if (!app) {
        activate(application, NULL);
        app = g_object_get_data(G_OBJECT(application), "arcade-installer-app");
    }
    if (app && n_files > 0) {
        char *path = g_file_get_path(files[0]);
        if (path) { load_package(app, path); g_free(path); }
        gtk_window_present(GTK_WINDOW(app->window));
    }
}

static char *platform_description(void) {
    struct utsname info;
    if (uname(&info) != 0)
        return g_strdup("Platform: Linux");

    const char *desktop = g_getenv("XDG_CURRENT_DESKTOP");
    if (desktop && *desktop)
        return g_strdup_printf("Platform: %s (%s)", info.sysname, info.machine);
    return g_strdup_printf("Platform: %s (%s)", info.sysname, info.machine);
}

static GtkWidget *centered_label(const char *text, const char *style_class) {
    GtkWidget *label = gtk_label_new(text);
    gtk_label_set_justify(GTK_LABEL(label), GTK_JUSTIFY_CENTER);
    gtk_label_set_wrap(GTK_LABEL(label), TRUE);
    gtk_widget_set_halign(label, GTK_ALIGN_CENTER);
    if (style_class)
        gtk_widget_add_css_class(label, style_class);
    return label;
}

static void activate(GtkApplication *application, gpointer user_data) {
    (void)user_data;
    App *app = g_new0(App, 1);
    app->window = adw_application_window_new(GTK_APPLICATION(application));
    gtk_window_set_title(GTK_WINDOW(app->window), "Arcade Installer");
    gtk_window_set_default_size(GTK_WINDOW(app->window), 400, 500);
    gtk_window_set_resizable(GTK_WINDOW(app->window), FALSE);

    AdwToolbarView *toolbar = ADW_TOOLBAR_VIEW(adw_toolbar_view_new());
    AdwHeaderBar *header = ADW_HEADER_BAR(adw_header_bar_new());
    GtkWidget *header_title = gtk_label_new("Arcade Installer");
    gtk_widget_add_css_class(header_title, "title");
    adw_header_bar_set_title_widget(header, header_title);
    adw_toolbar_view_add_top_bar(toolbar, GTK_WIDGET(header));

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 18);
    gtk_widget_set_margin_top(root, 24);
    gtk_widget_set_margin_bottom(root, 22);
    gtk_widget_set_margin_start(root, 24);
    gtk_widget_set_margin_end(root, 24);
    adw_toolbar_view_set_content(toolbar, root);
    adw_application_window_set_content(ADW_APPLICATION_WINDOW(app->window), GTK_WIDGET(toolbar));

    GtkWidget *details = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_valign(details, GTK_ALIGN_CENTER);
    gtk_widget_set_vexpand(details, TRUE);
    gtk_box_append(GTK_BOX(root), details);

    app->icon = gtk_picture_new_for_filename(ARCADE_ICON_PATH);
    gtk_picture_set_content_fit(GTK_PICTURE(app->icon), GTK_CONTENT_FIT_CONTAIN);
    gtk_widget_set_size_request(app->icon, 96, 96);
    gtk_widget_set_halign(app->icon, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_bottom(app->icon, 10);
    gtk_box_append(GTK_BOX(details), app->icon);

    app->name = centered_label("Choose a package", "title-1");
    gtk_box_append(GTK_BOX(details), app->name);
    app->publisher = centered_label("Open a .deb or .rpm file to view details", "dim-label");
    gtk_box_append(GTK_BOX(details), app->publisher);
    app->version = centered_label("", "dim-label");
    gtk_box_append(GTK_BOX(details), app->version);

    char *platform = platform_description();
    GtkWidget *platform_label = centered_label(platform, "dim-label");
    gtk_widget_set_margin_top(platform_label, 8);
    gtk_box_append(GTK_BOX(details), platform_label);
    g_free(platform);

    app->progress = gtk_progress_bar_new();
    gtk_progress_bar_set_show_text(GTK_PROGRESS_BAR(app->progress), FALSE);
    gtk_widget_set_visible(app->progress, FALSE);
    gtk_box_append(GTK_BOX(root), app->progress);

    app->status = centered_label("", "dim-label");
    gtk_widget_set_visible(app->status, FALSE);
    gtk_box_append(GTK_BOX(root), app->status);

    GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_halign(buttons, GTK_ALIGN_FILL);
    gtk_box_append(GTK_BOX(root), buttons);

    GtkWidget *cancel = gtk_button_new_with_label("Cancel");
    gtk_widget_add_css_class(cancel, "pill");
    gtk_widget_set_hexpand(cancel, TRUE);
    g_signal_connect(cancel, "clicked", G_CALLBACK(on_cancel), app);
    gtk_box_append(GTK_BOX(buttons), cancel);

    GtkWidget *open = gtk_button_new_with_label("Select package…");
    gtk_widget_add_css_class(open, "pill");
    g_signal_connect(open, "clicked", G_CALLBACK(on_open_package), app);
    gtk_box_append(GTK_BOX(root), open);

    app->install = gtk_button_new_with_label("Install");
    gtk_widget_add_css_class(app->install, "suggested-action");
    gtk_widget_add_css_class(app->install, "pill");
    gtk_widget_set_hexpand(app->install, TRUE);
    gtk_widget_set_sensitive(app->install, FALSE);
    g_signal_connect(app->install, "clicked", G_CALLBACK(on_install), app);
    gtk_box_append(GTK_BOX(buttons), app->install);

    gtk_window_present(GTK_WINDOW(app->window));
    g_object_set_data(G_OBJECT(application), "arcade-installer-app", app);
}

int main(int argc, char **argv) {
    AdwApplication *application = adw_application_new(
        "com.arcade.Installer", G_APPLICATION_HANDLES_OPEN);
    g_signal_connect(application, "activate", G_CALLBACK(activate), NULL);
    g_signal_connect(application, "open", G_CALLBACK(on_open_files), NULL);
    int status = g_application_run(G_APPLICATION(application), argc, argv);
    g_object_unref(application);
    return status;
}
