/* poki_gui.c - Floating glass-style assistant card (GTK4 + layer-shell).
 *
 * SPDX-License-Identifier: <LICENSE>
 *
 * poki-gui is a thin, stateless display client for pokid. It polls
 * POKI_IPC_CMD_UI_STATE over the same 0600 local Unix socket as the CLI,
 * compares the monotonic seq field, and updates a rounded, semi-transparent
 * card rendered in a bottom-right Wayland layer-shell overlay. When the
 * compositor does not support wlr-layer-shell, it degrades to an undecorated
 * floating GTK window. Hidden state unmaps the window; the daemon decides when
 * replies disappear (ui.hide_ms), so the GUI stores no timers or state on disk.
 *
 * Security: text arrives already sanitized from pokid and is re-sanitized by
 * pokiUiStateParse(), so malformed payloads cannot inject control bytes or
 * Pango markup (labels never enable markup). The process reads no audio and
 * writes no files. `pokid` launches it lazily with a scrubbed environment when
 * ui.autostart is enabled; `--exit-on-disconnect` makes that child exit if the
 * daemon disappears.
 */

#include "poki_common.h"
#include "poki_ipc.h"
#include "poki_uistate.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <gtk/gtk.h>
#include <gtk4-layer-shell/gtk4-layer-shell.h>

/* =============================================================================
 * Constants and process-local state
 * ==========================================================================*/

#define POKI_GUI_POLL_MS 60        /* UI_STATE poll interval (ms). */
#define POKI_GUI_IO_TIMEOUT_MS 500 /* Socket send/recv bound per poll. */
#define POKI_GUI_CARD_WIDTH 420    /* Fixed card width in logical pixels. */
#define POKI_GUI_EDGE_MARGIN 44    /* Distance from screen edges (pixels). */
#define POKI_GUI_BODY_MAX_LINES 12 /* Visible reply lines before ellipsis. */

/* Static GUI state. Owned by the GTK main thread; written once during
 * startup and during activate, read by the poll/update callbacks. */
typedef struct pokiGuiApp {
    GtkApplication *application; /* GtkApplication instance. */
    GtkWindow *window;           /* Floating card window. */
    GtkWidget *dot;              /* Small colored status indicator. */
    GtkWidget *spinner;          /* Busy indicator shown in thinking mode. */
    GtkWidget *state_label;      /* Short uppercase mode caption. */
    GtkWidget *body_label;       /* Sanitized daemon text. */
    char socket_path[512];       /* Daemon Unix socket path. */
    int exit_on_disconnect;      /* 1: quit once a reachable daemon vanishes. */
    int connected_once;          /* 1 after the first successful UI_STATE poll. */
    int last_mode;               /* Last rendered mode, -1 before first update. */
    uint64_t last_seq;           /* Last rendered state sequence number. */
} pokiGuiApp;

static pokiGuiApp g_gui;

/* =============================================================================
 * Styling and state rendering
 * ==========================================================================*/

/* CSS for the transparent window, layered glass card, and typography. The
 * gradient is semi-transparent so the compositor content shows through. */
static const char gui_css[] =
    "window.poki-window { background-color: transparent; }\n"
    ".poki-card {\n"
    "  background-image: linear-gradient(155deg, rgba(34,38,58,0.74), "
    "rgba(8,10,20,0.66));\n"
    "  border: 1px solid rgba(255,255,255,0.20);\n"
    "  border-radius: 26px;\n"
    "  padding: 20px 24px 22px 24px;\n"
    "  color: #f4f6ff;\n"
    "  box-shadow: 0 20px 60px rgba(0,0,0,0.55);\n"
    "}\n"
    ".poki-brand { font-size: 11px; font-weight: 800; color: rgba(244,246,255,0.62); }\n"
    ".poki-state { font-size: 11px; font-weight: 700; color: rgba(244,246,255,0.72); }\n"
    ".poki-body { font-size: 19px; font-weight: 500; color: #f7f8ff; }\n"
    ".poki-body.error { color: #ffd0d0; }\n"
    ".poki-dot { min-width: 9px; min-height: 9px; border-radius: 999px; "
    "background-color: #8b9cff; }\n"
    ".poki-dot.thinking { background-color: #ffc56b; }\n"
    ".poki-dot.reply { background-color: #8ef2b6; }\n"
    ".poki-dot.error { background-color: #ff8f8f; }\n";

/* Apply one mode token as the dot class, replacing any previous one. */
static void updateDotClass(int mode) {
    static const char *const tokens[] = {"listening", "thinking", "reply", "error", NULL};

    for (int i = 0; tokens[i] != NULL; i++)
        gtk_widget_remove_css_class(g_gui.dot, tokens[i]);
    if (mode == POKI_UI_MODE_THINKING) gtk_widget_add_css_class(g_gui.dot, "thinking");
    else if (mode == POKI_UI_MODE_REPLY) gtk_widget_add_css_class(g_gui.dot, "reply");
    else if (mode == POKI_UI_MODE_ERROR) gtk_widget_add_css_class(g_gui.dot, "error");
    else gtk_widget_add_css_class(g_gui.dot, "listening");
}

/* Render one sanitized snapshot: hidden unmaps the window, all other modes
 * update captions/body and present the card when it was previously hidden. */
static void renderState(const pokiUiState *state) {
    const char *caption = "POKI";
    const char *text = state->text;
    int was_visible = 0;

    if (g_gui.window == NULL) return;
    was_visible = gtk_widget_get_visible(GTK_WIDGET(g_gui.window));

    if (state->mode == POKI_UI_MODE_HIDDEN) {
        if (was_visible) gtk_widget_set_visible(GTK_WIDGET(g_gui.window), FALSE);
        g_gui.last_mode = state->mode;
        g_gui.last_seq = state->seq;
        return;
    }

    switch (state->mode) {
        case POKI_UI_MODE_LISTENING:
            caption = "IN ASCOLTO";
            if (text == NULL || text[0] == '\0') text = "Dimmi pure.";
            break;
        case POKI_UI_MODE_THINKING:
            caption = "STO PENSANDO";
            if (text == NULL || text[0] == '\0') text = "Un attimo...";
            break;
        case POKI_UI_MODE_REPLY:
            caption = "POKI";
            break;
        case POKI_UI_MODE_ERROR:
            caption = "ERRORE";
            break;
        default:
            caption = "POKI";
            break;
    }

    gtk_label_set_text(GTK_LABEL(g_gui.state_label), caption);
    gtk_label_set_text(GTK_LABEL(g_gui.body_label), text != NULL ? text : "");
    updateDotClass(state->mode);

    if (state->mode == POKI_UI_MODE_ERROR) gtk_widget_add_css_class(g_gui.body_label, "error");
    else gtk_widget_remove_css_class(g_gui.body_label, "error");

    if (state->mode == POKI_UI_MODE_THINKING) {
        gtk_widget_set_visible(g_gui.spinner, TRUE);
        gtk_spinner_start(GTK_SPINNER(g_gui.spinner));
    } else {
        gtk_spinner_stop(GTK_SPINNER(g_gui.spinner));
        gtk_widget_set_visible(g_gui.spinner, FALSE);
    }

    gtk_widget_set_visible(GTK_WIDGET(g_gui.window), TRUE);
    if (!was_visible) gtk_window_present(g_gui.window);
    g_gui.last_mode = state->mode;
    g_gui.last_seq = state->seq;
}

/* =============================================================================
 * IPC polling
 * ==========================================================================*/

/* Set short send/receive timeouts so a wedged daemon cannot freeze the GTK
 * main loop; a timed-out poll simply retries on the next tick. */
static void setSocketTimeouts(int fd) {
    struct timeval tv;

    tv.tv_sec = 0;
    tv.tv_usec = POKI_GUI_IO_TIMEOUT_MS * 1000;
    (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

/* Read one UI_STATE frame from the daemon, returning POKI_OK only when a
 * complete frame was received and parsed.
 *
 * `*daemon_gone` is set only when connect() itself fails. A socket that
 * connected but did not answer within the timeout is a busy daemon (for
 * example while pokid waits on a synchronous LLM request), not a vanished
 * one, so --exit-on-disconnect must not quit on it. */
static int fetchUiState(pokiUiState *out, int *daemon_gone) {
    int fd = -1;
    int rc = pokiIpcConnect(g_gui.socket_path, &fd);
    pokiIpcFrame frame;

    *daemon_gone = 0;
    if (rc != POKI_OK) {
        *daemon_gone = 1;
        return rc;
    }
    setSocketTimeouts(fd);
    rc = pokiIpcSendFrame(fd, POKI_IPC_CMD_UI_STATE, NULL, 0);
    if (rc == POKI_OK) rc = pokiIpcRecvFrame(fd, &frame);
    close(fd);
    if (rc != POKI_OK) return rc;
    if (frame.cmd != POKI_IPC_CMD_UI_STATE) return POKI_EPARSE;
    return pokiUiStateParse(frame.payload, out);
}

/* Periodic poll callback driven by the GLib main loop. */
static gboolean onPollTick(gpointer user) {
    pokiUiState state;
    int daemon_gone = 0;
    int rc = POKI_OK;
    (void)user;

    rc = fetchUiState(&state, &daemon_gone);
    if (rc == POKI_OK) {
        g_gui.connected_once = 1;
        if (g_gui.last_mode < 0 || state.seq != g_gui.last_seq || state.mode != g_gui.last_mode)
            renderState(&state);
        return G_SOURCE_CONTINUE;
    }
    if (g_gui.connected_once && g_gui.exit_on_disconnect && daemon_gone) {
        g_application_quit(G_APPLICATION(g_gui.application));
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

/* =============================================================================
 * Window construction
 * ==========================================================================*/

/* Build the floating window, apply layer-shell when supported, and start the
 * IPC poll timer. Called once from GtkApplication::activate. */
static void onActivate(GtkApplication *app, gpointer user) {
    GtkWidget *window = NULL;
    GtkWidget *card = NULL;
    GtkWidget *header = NULL;
    GtkWidget *brand = NULL;
    GtkWidget *spacer = NULL;
    GtkCssProvider *css = NULL;
    (void)user;

    g_gui.application = app;
    window = gtk_application_window_new(app);
    g_gui.window = GTK_WINDOW(window);
    gtk_window_set_title(GTK_WINDOW(window), "poki");
    gtk_window_set_decorated(GTK_WINDOW(window), FALSE);
    gtk_window_set_resizable(GTK_WINDOW(window), FALSE);
    gtk_widget_add_css_class(window, "poki-window");

    if (gtk_layer_is_supported()) {
        gtk_layer_init_for_window(GTK_WINDOW(window));
        gtk_layer_set_namespace(GTK_WINDOW(window), "poki");
        gtk_layer_set_layer(GTK_WINDOW(window), GTK_LAYER_SHELL_LAYER_OVERLAY);
        gtk_layer_set_anchor(GTK_WINDOW(window), GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
        gtk_layer_set_anchor(GTK_WINDOW(window), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
        gtk_layer_set_keyboard_mode(GTK_WINDOW(window), GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
        gtk_layer_set_exclusive_zone(GTK_WINDOW(window), -1);
        gtk_layer_set_margin(GTK_WINDOW(window), GTK_LAYER_SHELL_EDGE_BOTTOM, POKI_GUI_EDGE_MARGIN);
        gtk_layer_set_margin(GTK_WINDOW(window), GTK_LAYER_SHELL_EDGE_RIGHT, POKI_GUI_EDGE_MARGIN);
    }

    card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(card, "poki-card");
    gtk_widget_set_size_request(card, POKI_GUI_CARD_WIDTH, -1);

    header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    g_gui.dot = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(g_gui.dot, "poki-dot");
    gtk_widget_set_valign(g_gui.dot, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(header), g_gui.dot);

    brand = gtk_label_new("POKI");
    gtk_widget_add_css_class(brand, "poki-brand");
    gtk_box_append(GTK_BOX(header), brand);

    spacer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(spacer, TRUE);
    gtk_box_append(GTK_BOX(header), spacer);

    g_gui.spinner = gtk_spinner_new();
    gtk_widget_set_visible(g_gui.spinner, FALSE);
    gtk_box_append(GTK_BOX(header), g_gui.spinner);

    g_gui.state_label = gtk_label_new("POKI");
    gtk_widget_add_css_class(g_gui.state_label, "poki-state");
    gtk_box_append(GTK_BOX(header), g_gui.state_label);
    gtk_box_append(GTK_BOX(card), header);

    g_gui.body_label = gtk_label_new("");
    gtk_widget_add_css_class(g_gui.body_label, "poki-body");
    gtk_label_set_wrap(GTK_LABEL(g_gui.body_label), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(g_gui.body_label), PANGO_WRAP_WORD_CHAR);
    gtk_label_set_max_width_chars(GTK_LABEL(g_gui.body_label), 34);
    gtk_label_set_lines(GTK_LABEL(g_gui.body_label), POKI_GUI_BODY_MAX_LINES);
    gtk_label_set_ellipsize(GTK_LABEL(g_gui.body_label), PANGO_ELLIPSIZE_END);
    gtk_label_set_xalign(GTK_LABEL(g_gui.body_label), 0.0f);
    gtk_widget_set_margin_top(g_gui.body_label, 14);
    gtk_box_append(GTK_BOX(card), g_gui.body_label);

    gtk_window_set_child(GTK_WINDOW(window), card);
    gtk_widget_set_visible(window, FALSE);

    css = gtk_css_provider_new();
#if GTK_CHECK_VERSION(4, 12, 0)
    gtk_css_provider_load_from_string(css, gui_css);
#else
    gtk_css_provider_load_from_data(css, gui_css, -1);
#endif
    gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(css),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(css);

    g_gui.last_mode = -1;
    g_gui.last_seq = 0;
    g_timeout_add(POKI_GUI_POLL_MS, onPollTick, NULL);
}

/* =============================================================================
 * Entry point
 * ==========================================================================*/

/* Print command-line usage to stdout. */
static void usage(const char *prog) {
    printf("Usage: %s [--socket PATH] [--exit-on-disconnect]\n", prog);
    printf("\n");
    printf("A floating glass-style card for pokid responses.\n");
    printf("  --socket PATH          Daemon Unix socket (default: XDG_RUNTIME_DIR)\n");
    printf("  --exit-on-disconnect   Quit when an already-reached daemon disappears\n");
    printf("  --help                 Show this help and exit\n");
    printf("  --version              Show version and exit\n");
}

/* Parse CLI flags, create the GTK application, and run until closed. */
int main(int argc, char **argv) {
    const char *prog = (argc > 0 && argv[0] != NULL) ? argv[0] : "poki-gui";
    char socket_path[512];
    char *gtk_argv[2];
    int i = 1;
    int rc = 0;

    memset(&g_gui, 0, sizeof(g_gui));
    g_gui.last_mode = -1;
    pokiIpcDefaultSocketPath(socket_path, sizeof(socket_path));

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            usage(prog);
            return 0;
        }
        if (strcmp(argv[i], "--version") == 0) {
            printf("poki-gui %s\n", pokiVersion());
            return 0;
        }
        if (strcmp(argv[i], "--exit-on-disconnect") == 0) {
            g_gui.exit_on_disconnect = 1;
            continue;
        }
        if (strcmp(argv[i], "--socket") == 0 && i + 1 < argc) {
            const char *path = argv[++i];
            if (path[0] == '\0' || strlen(path) >= sizeof(socket_path)) {
                fprintf(stderr, "%s: invalid socket path\n", prog);
                return 2;
            }
            snprintf(socket_path, sizeof(socket_path), "%s", path);
            continue;
        }
        fprintf(stderr, "%s: unknown or incomplete option: %s\n", prog, argv[i]);
        return 2;
    }
    if (socket_path[0] == '\0') {
        fprintf(stderr, "%s: socket path too long\n", prog);
        return 2;
    }
    snprintf(g_gui.socket_path, sizeof(g_gui.socket_path), "%s", socket_path);

    g_gui.application = gtk_application_new("org.poki.Gui", G_APPLICATION_NON_UNIQUE);
    if (g_gui.application == NULL) {
        fprintf(stderr, "%s: cannot create GTK application\n", prog);
        return 1;
    }
    g_signal_connect(g_gui.application, "activate", G_CALLBACK(onActivate), NULL);
    gtk_argv[0] = argv[0];
    gtk_argv[1] = NULL;
    rc = g_application_run(G_APPLICATION(g_gui.application), 1, gtk_argv);
    g_object_unref(g_gui.application);
    return rc;
}
