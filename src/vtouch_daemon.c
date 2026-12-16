#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define BITS_PER_LONG (sizeof(unsigned long) * 8)
#define NBITS(x) ((((x) - 1) / BITS_PER_LONG) + 1)
#define TEST_BIT(bit, arr) (((arr)[(bit) / BITS_PER_LONG] >> ((bit) % BITS_PER_LONG)) & 1UL)

/* Coalesce high-rate mouse reports to at most ~60 updates/s. */
#define POINTER_EMIT_INTERVAL_MS 16LL
#define OVERLAY_EMIT_INTERVAL_MS 16LL
#define COORD_PROBE_INTERVAL_MS 250LL

typedef enum {
    CURSOR_MODE_OVERLAY = 0,
    CURSOR_MODE_STYLUS = 1,
    CURSOR_MODE_BOTH = 2
} CursorMode;

typedef enum {
    COORD_CONFIG_SYSTEM = 0,
    COORD_CONFIG_DIRECT = 1,
    COORD_CONFIG_AUTO = 2
} CoordConfig;

static volatile sig_atomic_t g_running = 1;

typedef struct {
    int uinput_fd;
    int cursor_fd;
    int mouse_fd;
    int udp_fd;
    struct sockaddr_in udp_addr;

    int width;
    int height;
    int max_x;
    int max_y;

    int vp_x0;
    int vp_y0;
    int vp_x1;
    int vp_y1;

    /*
     * coord_direct == 0: system mode. Raw coordinates use the Android
     * InputReader physical viewport (letterboxed by wm size override).
     * coord_direct == 1: direct/raw-consumer mode. Raw coordinates use the
     * full uinput axis range, matching black_snow's ImGui menu math.
     *
     * When an external evdev consumer (black_snow) EVIOCGRABs our uinput
     * event node, auto mode selects direct; otherwise system.
     */
    CoordConfig coord_config;
    int coord_direct;
    int touch_probe_fd;
    long long last_coord_probe_ms;
    long long last_coord_open_error_ms;

    int rotation;
    int auto_rot;
    int touch_down;
    int32_t tracking_id;
    double cur_nx;
    double cur_ny;

    int mouse_enabled;
    int touch_mode; /* 1 = virtual touch bridge, 0 = passthrough mouse */
    int mouse_grabbed;
    int left_down;
    int cursor_visible;
    int overlay_visible;
    int idle_hide_ms;
    CursorMode cursor_mode;
    int cursor_port;
    double sensitivity;
    double cur_px;
    double cur_py;
    int pending_dx;
    int pending_dy;
    int pending_wheel;
    long long last_mouse_ms;
    long long last_activity_ms;
    long long last_rot_check_ms;
    long long last_mouse_scan_ms;

    int pointer_dirty;
    long long last_pointer_emit_ms;

    int overlay_pending;
    char overlay_pending_cmd;
    int overlay_pending_px;
    int overlay_pending_py;
    int overlay_pending_pressed;
    long long last_overlay_emit_ms;

    char rotation_file[256];
    char event_path[128];
    char cursor_event_path[128];
    char mouse_path[128];
    char mouse_spec[128];
} VTouchState;

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static void install_signal_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static void sleep_ms(int ms) {
    if (ms <= 0) {
        return;
    }
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR && g_running) {
    }
}

static double clamp01(double v) {
    if (v < 0.0) return 0.0;
    if (v > 1.0) return 1.0;
    return v;
}

static double clamp_dbl(double v, double lo, double hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static int clamp_int(int v, int lo, int hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static void get_raw_bounds(const VTouchState *st, int direct,
                           int *xlo, int *ylo, int *xhi, int *yhi) {
    if (direct) {
        *xlo = 0;
        *ylo = 0;
        *xhi = st->width - 1;
        *yhi = st->height - 1;
    } else {
        *xlo = st->vp_x0;
        *ylo = st->vp_y0;
        *xhi = st->vp_x1 - 1;
        *yhi = st->vp_y1 - 1;
    }
}

static void get_active_raw_bounds(const VTouchState *st,
                                  int *xlo, int *ylo, int *xhi, int *yhi) {
    get_raw_bounds(st, st->coord_direct, xlo, ylo, xhi, yhi);
}

static void clamp_cursor_to_viewport(VTouchState *st) {
    int xlo, ylo, xhi, yhi;
    get_active_raw_bounds(st, &xlo, &ylo, &xhi, &yhi);
    st->cur_px = clamp_dbl(st->cur_px, (double)xlo, (double)xhi);
    st->cur_py = clamp_dbl(st->cur_py, (double)ylo, (double)yhi);
}

static void map_norm_to_abs(const VTouchState *st, double nx, double ny, int *out_x, int *out_y) {
    double cx = clamp01(nx);
    double cy = clamp01(ny);
    double rx = cx;
    double ry = cy;

    switch (st->rotation) {
        case 90:
            rx = 1.0 - cy;
            ry = cx;
            break;
        case 180:
            rx = 1.0 - cx;
            ry = 1.0 - cy;
            break;
        case 270:
            rx = cy;
            ry = 1.0 - cx;
            break;
        case 0:
        default:
            rx = cx;
            ry = cy;
            break;
    }

    int xlo, ylo, xhi, yhi;
    get_active_raw_bounds(st, &xlo, &ylo, &xhi, &yhi);
    int span_x = xhi - xlo;
    int span_y = yhi - ylo;
    *out_x = clamp_int(xlo + (int)llround(rx * (double)span_x), xlo, xhi);
    *out_y = clamp_int(ylo + (int)llround(ry * (double)span_y), ylo, yhi);
}

static int emit_event(int fd, uint16_t type, uint16_t code, int32_t value) {
    if (fd < 0) return -1;
    struct input_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.type = type;
    ev.code = code;
    ev.value = value;
    ssize_t n = write(fd, &ev, sizeof(ev));
    return (n == (ssize_t)sizeof(ev)) ? 0 : -1;
}

static void emit_syn(int fd) {
    emit_event(fd, EV_SYN, SYN_REPORT, 0);
}

static const char *cursor_mode_str(CursorMode mode) {
    switch (mode) {
        case CURSOR_MODE_STYLUS: return "stylus";
        case CURSOR_MODE_BOTH: return "both";
        case CURSOR_MODE_OVERLAY:
        default: return "overlay";
    }
}

static void init_udp_cursor(VTouchState *st) {
    if (st->cursor_mode == CURSOR_MODE_STYLUS) {
        return;
    }
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        fprintf(stderr, "udp cursor socket failed: %s\n", strerror(errno));
        return;
    }
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags >= 0) {
        fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    }
    memset(&st->udp_addr, 0, sizeof(st->udp_addr));
    st->udp_addr.sin_family = AF_INET;
    st->udp_addr.sin_port = htons((uint16_t)st->cursor_port);
    st->udp_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    st->udp_fd = fd;
}

static void overlay_send_now(VTouchState *st, char cmd, int px, int py, int pressed) {
    int xlo, ylo, xhi, yhi;
    get_active_raw_bounds(st, &xlo, &ylo, &xhi, &yhi);
    double span_x = (double)(xhi - xlo);
    double span_y = (double)(yhi - ylo);
    double rx = (span_x > 0.0) ? clamp01(((double)px - (double)xlo) / span_x) : 0.5;
    double ry = (span_y > 0.0) ? clamp01(((double)py - (double)ylo) / span_y) : 0.5;

    double sx = rx;
    double sy = ry;
    switch (st->rotation) {
        case 90:
            sx = ry;
            sy = 1.0 - rx;
            break;
        case 180:
            sx = 1.0 - rx;
            sy = 1.0 - ry;
            break;
        case 270:
            sx = 1.0 - ry;
            sy = rx;
            break;
        case 0:
        default:
            sx = rx;
            sy = ry;
            break;
    }

    char msg[96];
    int len = snprintf(msg, sizeof(msg), "%c %.5f %.5f %d\n", cmd, sx, sy, pressed ? 1 : 0);
    if (len > 0) {
        sendto(st->udp_fd, msg, (size_t)len, 0,
               (struct sockaddr *)&st->udp_addr, sizeof(st->udp_addr));
        st->overlay_visible = 1;
    }
}

static void overlay_send_pos(VTouchState *st, char cmd, int px, int py, int pressed) {
    if (st->udp_fd < 0) return;

    if (!st->overlay_visible && cmd == 'P') {
        cmd = 'T';
    }

    /*
     * A 1000 Hz mouse produces one SYN_REPORT per millisecond. Sending a UDP
     * packet and a SurfaceControl transaction for every report pegs
     * SurfaceFlinger and can starve the input/system_server threads.
     * Keep only the latest pending position and paint at most once per frame.
     * T (force retop) is rare and still bypasses the limiter.
     */
    long long now = now_ms();
    if (cmd != 'T' && now - st->last_overlay_emit_ms < OVERLAY_EMIT_INTERVAL_MS) {
        st->overlay_pending = 1;
        st->overlay_pending_cmd = cmd;
        st->overlay_pending_px = px;
        st->overlay_pending_py = py;
        st->overlay_pending_pressed = pressed;
        return;
    }

    overlay_send_now(st, cmd, px, py, pressed);
    st->last_overlay_emit_ms = now;
    st->overlay_pending = 0;
}

static void overlay_flush_pending(VTouchState *st) {
    if (!st->overlay_pending) return;
    long long now = now_ms();
    if (now - st->last_overlay_emit_ms < OVERLAY_EMIT_INTERVAL_MS) return;

    st->overlay_pending = 0;
    overlay_send_now(st, st->overlay_pending_cmd, st->overlay_pending_px,
                     st->overlay_pending_py, st->overlay_pending_pressed);
    st->last_overlay_emit_ms = now;
}

static void overlay_hide(VTouchState *st) {
    if (st->udp_fd < 0) return;
    const char msg[] = "H\n";
    sendto(st->udp_fd, msg, sizeof(msg) - 1, 0,
           (struct sockaddr *)&st->udp_addr, sizeof(st->udp_addr));
    st->overlay_visible = 0;
    st->overlay_pending = 0;
}

static void hover_show_at(VTouchState *st, int px, int py) {
    if (st->cursor_fd >= 0) {
        emit_event(st->cursor_fd, EV_ABS, ABS_X, px);
        emit_event(st->cursor_fd, EV_ABS, ABS_Y, py);
        emit_event(st->cursor_fd, EV_ABS, ABS_DISTANCE, 20);
        emit_event(st->cursor_fd, EV_ABS, ABS_PRESSURE, 0);
        emit_event(st->cursor_fd, EV_KEY, BTN_TOOL_PEN, 1);
        emit_event(st->cursor_fd, EV_KEY, BTN_TOUCH, 0);
        emit_syn(st->cursor_fd);
        st->cursor_visible = 1;
    }
    overlay_send_pos(st, 'P', px, py, 0);
}

static void hover_hide(VTouchState *st) {
    if (st->cursor_fd < 0 || !st->cursor_visible) return;
    emit_event(st->cursor_fd, EV_ABS, ABS_DISTANCE, 0);
    emit_event(st->cursor_fd, EV_KEY, BTN_TOUCH, 0);
    emit_event(st->cursor_fd, EV_KEY, BTN_TOOL_PEN, 0);
    emit_syn(st->cursor_fd);
    st->cursor_visible = 0;
}

static void touch_down_abs(VTouchState *st, int px, int py) {
    int xlo, ylo, xhi, yhi;
    get_active_raw_bounds(st, &xlo, &ylo, &xhi, &yhi);
    px = clamp_int(px, xlo, xhi);
    py = clamp_int(py, ylo, yhi);

    if (!st->touch_down) {
        st->tracking_id++;
        if (st->tracking_id <= 0 || st->tracking_id > 65535) {
            st->tracking_id = 1;
        }
        emit_event(st->uinput_fd, EV_ABS, ABS_MT_SLOT, 0);
        emit_event(st->uinput_fd, EV_ABS, ABS_MT_TRACKING_ID, st->tracking_id);
        emit_event(st->uinput_fd, EV_ABS, ABS_MT_POSITION_X, px);
        emit_event(st->uinput_fd, EV_ABS, ABS_MT_POSITION_Y, py);
        emit_event(st->uinput_fd, EV_ABS, ABS_MT_TOUCH_MAJOR, 30);
        emit_event(st->uinput_fd, EV_ABS, ABS_MT_TOUCH_MINOR, 20);
        emit_event(st->uinput_fd, EV_ABS, ABS_X, px);
        emit_event(st->uinput_fd, EV_ABS, ABS_Y, py);
        emit_event(st->uinput_fd, EV_KEY, BTN_TOUCH, 1);
        emit_event(st->uinput_fd, EV_KEY, BTN_TOOL_FINGER, 1);
        emit_syn(st->uinput_fd);
        st->touch_down = 1;
    } else {
        emit_event(st->uinput_fd, EV_ABS, ABS_MT_SLOT, 0);
        emit_event(st->uinput_fd, EV_ABS, ABS_MT_POSITION_X, px);
        emit_event(st->uinput_fd, EV_ABS, ABS_MT_POSITION_Y, py);
        emit_event(st->uinput_fd, EV_ABS, ABS_X, px);
        emit_event(st->uinput_fd, EV_ABS, ABS_Y, py);
        emit_syn(st->uinput_fd);
    }
}

static void touch_move_abs(VTouchState *st, int px, int py) {
    if (!st->touch_down) return;
    int xlo, ylo, xhi, yhi;
    get_active_raw_bounds(st, &xlo, &ylo, &xhi, &yhi);
    px = clamp_int(px, xlo, xhi);
    py = clamp_int(py, ylo, yhi);
    emit_event(st->uinput_fd, EV_ABS, ABS_MT_SLOT, 0);
    emit_event(st->uinput_fd, EV_ABS, ABS_MT_POSITION_X, px);
    emit_event(st->uinput_fd, EV_ABS, ABS_MT_POSITION_Y, py);
    emit_event(st->uinput_fd, EV_ABS, ABS_X, px);
    emit_event(st->uinput_fd, EV_ABS, ABS_Y, py);
    emit_syn(st->uinput_fd);
}

static void touch_down_at(VTouchState *st, double nx, double ny) {
    int px = 0, py = 0;
    st->cur_nx = clamp01(nx);
    st->cur_ny = clamp01(ny);
    map_norm_to_abs(st, st->cur_nx, st->cur_ny, &px, &py);
    st->cur_px = (double)px;
    st->cur_py = (double)py;
    touch_down_abs(st, px, py);
    overlay_send_pos(st, 'P', px, py, 1);
}

static void touch_move_to(VTouchState *st, double nx, double ny) {
    int px = 0, py = 0;
    st->cur_nx = clamp01(nx);
    st->cur_ny = clamp01(ny);
    map_norm_to_abs(st, st->cur_nx, st->cur_ny, &px, &py);
    st->cur_px = (double)px;
    st->cur_py = (double)py;
    touch_move_abs(st, px, py);
    overlay_send_pos(st, 'P', px, py, st->touch_down ? 1 : 0);
}

static void touch_up(VTouchState *st) {
    if (!st->touch_down) {
        return;
    }
    emit_event(st->uinput_fd, EV_ABS, ABS_MT_SLOT, 0);
    emit_event(st->uinput_fd, EV_ABS, ABS_MT_TRACKING_ID, -1);
    emit_event(st->uinput_fd, EV_KEY, BTN_TOUCH, 0);
    emit_event(st->uinput_fd, EV_KEY, BTN_TOOL_FINGER, 0);
    emit_syn(st->uinput_fd);
    st->touch_down = 0;
    overlay_send_pos(st, 'P', (int)llround(st->cur_px), (int)llround(st->cur_py), 0);
}

static void perform_tap(VTouchState *st, double nx, double ny, int hold_ms) {
    if (hold_ms < 1) hold_ms = 40;
    if (hold_ms > 5000) hold_ms = 5000;
    touch_down_at(st, nx, ny);
    sleep_ms(hold_ms);
    touch_up(st);
}

static void perform_swipe(VTouchState *st, double x1, double y1, double x2, double y2, int steps, int duration_ms) {
    if (steps < 1) steps = 10;
    if (steps > 200) steps = 200;
    if (duration_ms < 0) duration_ms = 120;
    if (duration_ms > 10000) duration_ms = 10000;

    int step_ms = (steps > 0) ? (duration_ms / steps) : 0;
    if (step_ms < 1 && duration_ms > 0) step_ms = 1;

    touch_down_at(st, x1, y1);
    for (int i = 1; i <= steps && g_running; i++) {
        sleep_ms(step_ms);
        double t = (double)i / (double)steps;
        double ix = x1 + (x2 - x1) * t;
        double iy = y1 + (y2 - y1) * t;
        touch_move_to(st, ix, iy);
    }
    touch_up(st);
}

static void perform_wheel_swipe_abs(VTouchState *st, int wheel_delta) {
    if (wheel_delta == 0) return;
    int vx = 0, vy = 0;
    switch (st->rotation) {
        case 90:  vx = -1; vy = 0;  break;
        case 180: vx = 0;  vy = -1; break;
        case 270: vx = 1;  vy = 0;  break;
        case 0:
        default:  vx = 0;  vy = 1;  break;
    }

    double span = (double)wheel_delta * 140.0;
    if (span > 420.0) span = 420.0;
    if (span < -420.0) span = -420.0;

    int x1 = (int)llround(st->cur_px);
    int y1 = (int)llround(st->cur_py);
    int xlo, ylo, xhi, yhi;
    get_active_raw_bounds(st, &xlo, &ylo, &xhi, &yhi);
    int x2 = clamp_int(x1 + (int)llround((double)vx * span), xlo, xhi);
    int y2 = clamp_int(y1 + (int)llround((double)vy * span), ylo, yhi);

    hover_hide(st);
    touch_down_abs(st, x1, y1);
    const int steps = 6;
    for (int i = 1; i <= steps && g_running; i++) {
        sleep_ms(10);
        double t = (double)i / (double)steps;
        int ix = x1 + (int)llround((double)(x2 - x1) * t);
        int iy = y1 + (int)llround((double)(y2 - y1) * t);
        touch_move_abs(st, ix, iy);
    }
    touch_up(st);
    if (st->touch_mode && !st->left_down) {
        hover_show_at(st, (int)llround(st->cur_px), (int)llround(st->cur_py));
    }
}

static int setup_abs_axis(int fd, uint16_t code, int32_t min_v, int32_t max_v) {
    if (ioctl(fd, UI_SET_ABSBIT, code) < 0) {
        return -1;
    }
    struct uinput_abs_setup abs_setup;
    memset(&abs_setup, 0, sizeof(abs_setup));
    abs_setup.code = code;
    abs_setup.absinfo.minimum = min_v;
    abs_setup.absinfo.maximum = max_v;
    abs_setup.absinfo.fuzz = 0;
    abs_setup.absinfo.flat = 0;
    abs_setup.absinfo.resolution = 0;
    return ioctl(fd, UI_ABS_SETUP, &abs_setup);
}

static void resolve_event_node(int uinput_fd, char *out_path, size_t out_sz) {
    snprintf(out_path, out_sz, "unknown");
    char sysname[64];
    memset(sysname, 0, sizeof(sysname));
    if (ioctl(uinput_fd, UI_GET_SYSNAME(sizeof(sysname)), sysname) < 0) {
        return;
    }

    char sys_dir[160];
    snprintf(sys_dir, sizeof(sys_dir), "/sys/devices/virtual/input/%s", sysname);

    for (int attempt = 0; attempt < 20; attempt++) {
        DIR *dir = opendir(sys_dir);
        if (dir) {
            struct dirent *ent;
            while ((ent = readdir(dir)) != NULL) {
                if (strncmp(ent->d_name, "event", 5) == 0) {
                    snprintf(out_path, out_sz, "/dev/input/%s", ent->d_name);
                    closedir(dir);
                    return;
                }
            }
            closedir(dir);
        }
        sleep_ms(25);
    }
}

static int create_uinput_touch(VTouchState *st, const char *name, uint16_t bustype) {
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) {
        fprintf(stderr, "open(/dev/uinput) failed: %s (errno=%d)\n", strerror(errno), errno);
        return -1;
    }

    if (ioctl(fd, UI_SET_EVBIT, EV_SYN) < 0 ||
        ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0 ||
        ioctl(fd, UI_SET_EVBIT, EV_ABS) < 0) {
        fprintf(stderr, "UI_SET_EVBIT failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }

    if (ioctl(fd, UI_SET_KEYBIT, BTN_TOUCH) < 0 ||
        ioctl(fd, UI_SET_KEYBIT, BTN_TOOL_FINGER) < 0) {
        fprintf(stderr, "UI_SET_KEYBIT failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }

    /* Strictly set INPUT_PROP_DIRECT and never INPUT_PROP_POINTER */
    if (ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_DIRECT) < 0) {
        fprintf(stderr, "UI_SET_PROPBIT(INPUT_PROP_DIRECT) failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }

    if (setup_abs_axis(fd, ABS_X, 0, st->max_x) < 0 ||
        setup_abs_axis(fd, ABS_Y, 0, st->max_y) < 0 ||
        setup_abs_axis(fd, ABS_MT_SLOT, 0, 9) < 0 ||
        setup_abs_axis(fd, ABS_MT_TRACKING_ID, 0, 65535) < 0 ||
        setup_abs_axis(fd, ABS_MT_POSITION_X, 0, st->max_x) < 0 ||
        setup_abs_axis(fd, ABS_MT_POSITION_Y, 0, st->max_y) < 0 ||
        setup_abs_axis(fd, ABS_MT_TOUCH_MAJOR, 0, 255) < 0 ||
        setup_abs_axis(fd, ABS_MT_TOUCH_MINOR, 0, 255) < 0) {
        fprintf(stderr, "setup_abs_axis failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }

    struct uinput_setup usetup;
    memset(&usetup, 0, sizeof(usetup));
    usetup.id.bustype = bustype;
    usetup.id.vendor = 0x18d1;
    usetup.id.product = 0x5001;
    usetup.id.version = 0x0100;
    snprintf(usetup.name, UINPUT_MAX_NAME_SIZE, "%s", name);

    if (ioctl(fd, UI_DEV_SETUP, &usetup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        fprintf(stderr, "uinput touch create failed: %s (errno=%d)\n", strerror(errno), errno);
        close(fd);
        return -1;
    }

    st->uinput_fd = fd;
    resolve_event_node(fd, st->event_path, sizeof(st->event_path));
    return 0;
}

static int create_uinput_cursor(VTouchState *st) {
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) {
        fprintf(stderr, "open(/dev/uinput) for cursor failed: %s\n", strerror(errno));
        return -1;
    }

    /* Non-MT stylus hover device: deliberately NO ABS_MT_* axes */
    if (ioctl(fd, UI_SET_EVBIT, EV_SYN) < 0 ||
        ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0 ||
        ioctl(fd, UI_SET_EVBIT, EV_ABS) < 0 ||
        ioctl(fd, UI_SET_KEYBIT, BTN_TOOL_PEN) < 0 ||
        ioctl(fd, UI_SET_KEYBIT, BTN_TOUCH) < 0 ||
        ioctl(fd, UI_SET_PROPBIT, INPUT_PROP_DIRECT) < 0 ||
        setup_abs_axis(fd, ABS_X, 0, st->max_x) < 0 ||
        setup_abs_axis(fd, ABS_Y, 0, st->max_y) < 0 ||
        setup_abs_axis(fd, ABS_DISTANCE, 0, 100) < 0 ||
        setup_abs_axis(fd, ABS_PRESSURE, 0, 255) < 0) {
        fprintf(stderr, "setup cursor uinput failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }

    struct uinput_setup usetup;
    memset(&usetup, 0, sizeof(usetup));
    usetup.id.bustype = BUS_VIRTUAL;
    usetup.id.vendor = 0x18d1;
    usetup.id.product = 0x5002;
    usetup.id.version = 0x0100;
    snprintf(usetup.name, UINPUT_MAX_NAME_SIZE, "vtouch-cursor");

    if (ioctl(fd, UI_DEV_SETUP, &usetup) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        fprintf(stderr, "uinput cursor create failed: %s\n", strerror(errno));
        close(fd);
        return -1;
    }

    st->cursor_fd = fd;
    resolve_event_node(fd, st->cursor_event_path, sizeof(st->cursor_event_path));
    return 0;
}

static int find_mouse_device(char *out_path, size_t out_sz) {
    DIR *dir = opendir("/dev/input");
    if (!dir) {
        fprintf(stderr, "opendir(/dev/input) failed: %s\n", strerror(errno));
        return -1;
    }

    int best_idx = -1;
    char best_path[128] = {0};
    struct dirent *ent;

    while ((ent = readdir(dir)) != NULL) {
        if (strncmp(ent->d_name, "event", 5) != 0) {
            continue;
        }
        int idx = atoi(ent->d_name + 5);
        char path[128];
        snprintf(path, sizeof(path), "/dev/input/%s", ent->d_name);

        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) {
            continue;
        }

        char name[256];
        memset(name, 0, sizeof(name));
        if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0) {
            close(fd);
            continue;
        }
        if (strncmp(name, "vtouch-", 7) == 0 || strcmp(name, "generic-touchscreen") == 0) {
            close(fd);
            continue;
        }

        unsigned long relbits[NBITS(REL_MAX + 1)];
        unsigned long keybits[NBITS(KEY_MAX + 1)];
        memset(relbits, 0, sizeof(relbits));
        memset(keybits, 0, sizeof(keybits));
        if (ioctl(fd, EVIOCGBIT(EV_REL, sizeof(relbits)), relbits) < 0 ||
            ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) < 0) {
            close(fd);
            continue;
        }

        if (TEST_BIT(REL_X, relbits) && TEST_BIT(REL_Y, relbits) && TEST_BIT(BTN_LEFT, keybits)) {
            if (best_idx < 0 || idx < best_idx) {
                best_idx = idx;
                snprintf(best_path, sizeof(best_path), "%s", path);
            }
        }
        close(fd);
    }
    closedir(dir);

    if (best_idx < 0) {
        return -1;
    }
    snprintf(out_path, out_sz, "%s", best_path);
    return 0;
}

static int open_and_grab_mouse(VTouchState *st, const char *mouse_spec, int quiet) {
    char candidate[128];
    if (strcmp(mouse_spec, "auto") == 0) {
        if (find_mouse_device(candidate, sizeof(candidate)) < 0) {
            if (!quiet) {
                fprintf(stderr, "No physical EV_REL+BTN_LEFT mouse found in /dev/input/event*\n");
            }
            return -1;
        }
    } else {
        snprintf(candidate, sizeof(candidate), "%s", mouse_spec);
    }

    int fd = open(candidate, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        if (!quiet) {
            fprintf(stderr, "open(%s) failed: %s (errno=%d)\n", candidate, strerror(errno), errno);
        }
        return -1;
    }
    int grabbed = 0;
    if (st->touch_mode) {
        if (ioctl(fd, EVIOCGRAB, 1) < 0) {
            if (!quiet) {
                fprintf(stderr, "EVIOCGRAB(%s) failed: %s (errno=%d)\n", candidate, strerror(errno), errno);
            }
            close(fd);
            return -1;
        }
        grabbed = 1;
    }

    snprintf(st->mouse_path, sizeof(st->mouse_path), "%s", candidate);
    st->mouse_fd = fd;
    st->mouse_grabbed = grabbed;
    st->pending_dx = 0;
    st->pending_dy = 0;
    st->pending_wheel = 0;
    st->pointer_dirty = 0;
    st->last_mouse_ms = now_ms();
    st->last_activity_ms = st->last_mouse_ms;
    st->last_pointer_emit_ms = st->last_mouse_ms;
    return 0;
}

static void detach_mouse_device(VTouchState *st) {
    if (st->touch_down && st->left_down) {
        touch_up(st);
    }
    st->left_down = 0;
    st->mouse_grabbed = 0;
    st->pending_dx = 0;
    st->pending_dy = 0;
    st->pending_wheel = 0;
    st->pointer_dirty = 0;
    hover_hide(st);
    overlay_hide(st);
    if (st->mouse_fd >= 0) {
        close(st->mouse_fd);
        st->mouse_fd = -1;
    }
    snprintf(st->mouse_path, sizeof(st->mouse_path), "waiting");
    st->last_mouse_scan_ms = now_ms();
    printf("MOUSE_DISCONNECTED\n");
    fflush(stdout);
}

/*
 * VTouchCursor runs inside app_process and reads the authoritative rotation
 * from DisplayManagerGlobal.getDisplayInfo(0).rotation without spawning any
 * shell command. It publishes that small integer here, and this daemon only
 * reads a local file. Do NOT go back to popen("dumpsys SurfaceFlinger"):
 * repeated full display dumps are very expensive and can wedge system_server.
 */
static int read_rotation_file(const char *path, int *out_deg) {
    if (!path || !path[0]) return -1;
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    int deg = -1;
    int n = fscanf(fp, "%d", &deg);
    fclose(fp);
    if (n != 1 || (deg != 0 && deg != 90 && deg != 180 && deg != 270)) {
        return -1;
    }
    *out_deg = deg;
    return 0;
}

static void refresh_orientation_if_needed(VTouchState *st, int force) {
    if (!st->auto_rot) return;
    if (!st->rotation_file[0]) return;
    long long now = now_ms();
    if (!force) {
        if (st->left_down || st->touch_down) return;
        if (now - st->last_mouse_ms < 400) return;
        if (now - st->last_rot_check_ms < 2000) return;
    }
    st->last_rot_check_ms = now;

    int deg = st->rotation;
    if (read_rotation_file(st->rotation_file, &deg) == 0 && deg != st->rotation) {
        st->rotation = deg;
        printf("AUTO_ROT rot=%d\n", st->rotation);
        fflush(stdout);
        if (st->touch_mode && (st->overlay_visible || st->touch_down)) {
            overlay_send_pos(st, 'T', (int)llround(st->cur_px), (int)llround(st->cur_py),
                             st->touch_down ? 1 : 0);
        }
    }
}

static const char *coord_mode_str(int direct) {
    return direct ? "direct" : "system";
}

/*
 * black_snow does not consume Android MotionEvents: it EVIOCGRABs our
 * /dev/input/eventN node directly and feeds ABS_MT coordinates into ImGui.
 * It scales raw coordinates linearly across the full device range to the
 * current logical display (1600x900 when landscape, 900x1600 portrait).
 * It does NOT know about the wm-size letterbox (physicalFrame) that
 * Android InputReader applies. Sending the letterboxed raw coordinates makes
 * pointer motion shrink towards the display center: center is exact, edges
 * drift inward.
 *
 * Detect who owns the grab and switch raw-coordinate convention:
 *   EBUSY  -> another evdev consumer grabbed it: full-range "direct" mapping
 *   success -> only Android InputReader is reading: "system" viewport mapping
 *
 * The probe grab is held for only one ioctl round trip and immediately
 * released, and never runs during an active touch/drag.
 */
static void probe_coord_mode(VTouchState *st, int force) {
    if (st->coord_config != COORD_CONFIG_AUTO) return;
    if (st->touch_down || st->left_down) return;
    long long now = now_ms();
    if (!force && now - st->last_coord_probe_ms < COORD_PROBE_INTERVAL_MS) return;
    st->last_coord_probe_ms = now;

    if (st->touch_probe_fd < 0) {
        /* devtmpfs/ueventd can take a few ms to materialize /dev/input/eventN. */
        st->touch_probe_fd = open(st->event_path, O_RDONLY | O_NONBLOCK);
        if (st->touch_probe_fd < 0) {
            if (now - st->last_coord_open_error_ms >= 10000) {
                st->last_coord_open_error_ms = now;
                fprintf(stderr, "coord probe open(%s) failed: %s (errno=%d); retrying in system mode\n",
                        st->event_path, strerror(errno), errno);
            }
            return;
        }
    }

    int new_direct = st->coord_direct;
    if (ioctl(st->touch_probe_fd, EVIOCGRAB, 1) == 0) {
        if (ioctl(st->touch_probe_fd, EVIOCGRAB, 0) < 0) {
            fprintf(stderr, "EVIOCGRAB(0) probe release failed: %s (errno=%d)\n",
                    strerror(errno), errno);
        }
        new_direct = 0;
    } else if (errno == EBUSY) {
        new_direct = 1;
    } else {
        return;
    }

    if (new_direct == st->coord_direct) return;

    /* Keep the visual cursor at the same normalized point across the switch. */
    int oxlo, oylo, oxhi, oyhi, nxlo, nylo, nxhi, nyhi;
    get_raw_bounds(st, st->coord_direct, &oxlo, &oylo, &oxhi, &oyhi);
    get_raw_bounds(st, new_direct, &nxlo, &nylo, &nxhi, &nyhi);
    double fx = (oxhi > oxlo) ? clamp01((st->cur_px - oxlo) / (double)(oxhi - oxlo)) : 0.5;
    double fy = (oyhi > oylo) ? clamp01((st->cur_py - oylo) / (double)(oyhi - oylo)) : 0.5;
    st->coord_direct = new_direct;
    st->cur_px = nxlo + fx * (double)(nxhi - nxlo);
    st->cur_py = nylo + fy * (double)(nyhi - nylo);
    st->pointer_dirty = 0;
    st->pending_dx = 0;
    st->pending_dy = 0;
    printf("TOUCH_COORDS mode=%s\n", coord_mode_str(st->coord_direct));
    fflush(stdout);

    if (st->overlay_visible) {
        overlay_send_pos(st, 'P', (int)llround(st->cur_px), (int)llround(st->cur_py),
                         st->touch_down ? 1 : 0);
    }
    if (st->cursor_fd >= 0 && st->cursor_visible) {
        hover_show_at(st, (int)llround(st->cur_px), (int)llround(st->cur_py));
    }
}

static void init_coord_probe(VTouchState *st) {
    if (st->coord_config != COORD_CONFIG_AUTO) return;
    st->last_coord_probe_ms = 0;
    probe_coord_mode(st, 1);
}

static void apply_mouse_delta(VTouchState *st, int dx, int dy) {
    double s = st->sensitivity;
    switch (st->rotation) {
        case 90:
            st->cur_px -= (double)dy * s;
            st->cur_py += (double)dx * s;
            break;
        case 180:
            st->cur_px -= (double)dx * s;
            st->cur_py -= (double)dy * s;
            break;
        case 270:
            st->cur_px += (double)dy * s;
            st->cur_py -= (double)dx * s;
            break;
        case 0:
        default:
            st->cur_px += (double)dx * s;
            st->cur_py += (double)dy * s;
            break;
    }
    clamp_cursor_to_viewport(st);
}

static void toggle_mouse_mode(VTouchState *st) {
    st->pointer_dirty = 0;
    st->last_pointer_emit_ms = now_ms();
    if (st->touch_mode) {
        if (st->touch_down) {
            touch_up(st);
        }
        st->left_down = 0;
        hover_hide(st);
        overlay_hide(st);
        if (st->mouse_fd >= 0 && st->mouse_grabbed) {
            if (ioctl(st->mouse_fd, EVIOCGRAB, 0) < 0) {
                fprintf(stderr, "EVIOCGRAB(0) on %s failed: %s (errno=%d)\n",
                        st->mouse_path, strerror(errno), errno);
            }
            st->mouse_grabbed = 0;
        }
        st->touch_mode = 0;
    } else {
        if (st->mouse_fd >= 0 && !st->mouse_grabbed) {
            if (ioctl(st->mouse_fd, EVIOCGRAB, 1) < 0) {
                fprintf(stderr, "EVIOCGRAB(1) on %s failed: %s (errno=%d), staying in passthrough\n",
                        st->mouse_path, strerror(errno), errno);
                st->touch_mode = 0;
                st->mouse_grabbed = 0;
                printf("MOUSE_MODE mode=passthrough grabbed=0 rot=%d\n", st->rotation);
                fflush(stdout);
                return;
            }
            st->mouse_grabbed = 1;
        }
        refresh_orientation_if_needed(st, 1);
        st->touch_mode = 1;
        st->last_activity_ms = now_ms();
        int px = (int)llround(st->cur_px);
        int py = (int)llround(st->cur_py);
        hover_show_at(st, px, py);
        overlay_send_pos(st, 'T', px, py, 0);
    }
    printf("MOUSE_MODE mode=%s grabbed=%d rot=%d\n",
           st->touch_mode ? "touch" : "passthrough", st->mouse_grabbed, st->rotation);
    fflush(stdout);
}

static void emit_mouse_motion(VTouchState *st) {
    if (!st->pointer_dirty) return;
    st->pointer_dirty = 0;
    st->last_pointer_emit_ms = now_ms();
    int px = (int)llround(st->cur_px);
    int py = (int)llround(st->cur_py);
    if (st->left_down) {
        touch_move_abs(st, px, py);
        overlay_send_pos(st, 'P', px, py, 1);
    } else {
        hover_show_at(st, px, py);
    }
}

static void maybe_emit_mouse_motion(VTouchState *st) {
    if (!st->pointer_dirty) return;
    if (now_ms() - st->last_pointer_emit_ms < POINTER_EMIT_INTERVAL_MS) return;
    emit_mouse_motion(st);
}

static void handle_mouse_events(VTouchState *st) {
    struct input_event evs[64];
    for (;;) {
        ssize_t rd = read(st->mouse_fd, evs, sizeof(evs));
        if (rd < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                break;
            }
            fprintf(stderr, "mouse read failed: %s (errno=%d)\n", strerror(errno), errno);
            detach_mouse_device(st);
            return;
        }
        if (rd == 0) {
            detach_mouse_device(st);
            return;
        }

        st->last_mouse_ms = now_ms();
        st->last_activity_ms = st->last_mouse_ms;
        int count = (int)(rd / (ssize_t)sizeof(struct input_event));
        for (int i = 0; i < count; i++) {
            struct input_event *ev = &evs[i];

            if (ev->type == EV_KEY && ev->code == BTN_MIDDLE) {
                if (ev->value == 0) {
                    toggle_mouse_mode(st);
                }
                continue;
            }

            if (ev->type == EV_KEY && ev->code == BTN_EXTRA) {
                if (ev->value == 1 && st->touch_mode) {
                    overlay_send_pos(st, 'T', (int)llround(st->cur_px), (int)llround(st->cur_py), st->left_down);
                }
                continue;
            }

            if (!st->touch_mode) {
                continue;
            }

            if (ev->type == EV_REL) {
                if (ev->code == REL_X) {
                    st->pending_dx += ev->value;
                } else if (ev->code == REL_Y) {
                    st->pending_dy += ev->value;
                } else if (ev->code == REL_WHEEL) {
                    st->pending_wheel += ev->value;
                }
            } else if (ev->type == EV_KEY) {
                if (ev->code == BTN_LEFT) {
                    if (ev->value == 1 && !st->left_down) {
                        if (st->pending_dx != 0 || st->pending_dy != 0) {
                            apply_mouse_delta(st, st->pending_dx, st->pending_dy);
                            st->pending_dx = 0;
                            st->pending_dy = 0;
                        }
                        st->pointer_dirty = 0;
                        st->last_pointer_emit_ms = now_ms();
                        st->left_down = 1;
                        hover_hide(st);
                        int px = (int)llround(st->cur_px);
                        int py = (int)llround(st->cur_py);
                        touch_down_abs(st, px, py);
                        overlay_send_pos(st, 'P', px, py, 1);
                    } else if (ev->value == 0 && st->left_down) {
                        st->left_down = 0;
                        if (st->pointer_dirty) {
                            int px = (int)llround(st->cur_px);
                            int py = (int)llround(st->cur_py);
                            st->pointer_dirty = 0;
                            touch_move_abs(st, px, py);
                        }
                        st->last_pointer_emit_ms = now_ms();
                        touch_up(st);
                        int px = (int)llround(st->cur_px);
                        int py = (int)llround(st->cur_py);
                        hover_show_at(st, px, py);
                    }
                } else if (ev->code == BTN_RIGHT) {
                    /* Intentionally ignored in touch mode to avoid accidental back/close */
                }
            } else if (ev->type == EV_SYN && ev->code == SYN_REPORT) {
                if (st->pending_dx != 0 || st->pending_dy != 0) {
                    apply_mouse_delta(st, st->pending_dx, st->pending_dy);
                    st->pending_dx = 0;
                    st->pending_dy = 0;
                    st->pointer_dirty = 1;
                }
                if (st->pending_wheel != 0 && !st->left_down) {
                    int w = st->pending_wheel;
                    st->pending_wheel = 0;
                    st->pointer_dirty = 0;
                    st->last_pointer_emit_ms = now_ms();
                    perform_wheel_swipe_abs(st, w);
                } else {
                    st->pending_wheel = 0;
                }
            }
        }
    }
    maybe_emit_mouse_motion(st);
}

static int create_listen_socket(int port) {
    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) {
        fprintf(stderr, "socket() failed: %s\n", strerror(errno));
        return -1;
    }

    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        fprintf(stderr, "bind(127.0.0.1:%d) failed: %s\n", port, strerror(errno));
        close(srv);
        return -1;
    }

    if (listen(srv, 4) < 0) {
        fprintf(stderr, "listen() failed: %s\n", strerror(errno));
        close(srv);
        return -1;
    }
    return srv;
}

static void send_reply(int client_fd, const char *msg) {
    size_t len = strlen(msg);
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(client_fd, msg + off, len - off, 0);
        if (n <= 0) {
            break;
        }
        off += (size_t)n;
    }
}

/* Returns 1 to keep connection open, 0 to close connection */
static int process_line(VTouchState *st, int client_fd, char *line) {
    size_t len = strlen(line);
    while (len > 0 && (line[len - 1] == '\r' || line[len - 1] == '\n' || line[len - 1] == ' ' || line[len - 1] == '\t')) {
        line[--len] = '\0';
    }
    char *p = line;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p == '\0') {
        return 1;
    }

    char cmd = p[0];
    if (p[1] != '\0' && p[1] != ' ' && p[1] != '\t') {
        send_reply(client_fd, "ERR unknown_cmd\n");
        return 1;
    }

    if (cmd == 'P') {
        char resp[512];
        snprintf(resp, sizeof(resp),
                 "OK PONG event=%s size=%dx%d rot=%d mouse=%s mode=%s grabbed=%d cursor_mode=%s idle_hide=%d vp=%d,%d,%d,%d coords=%s\n",
                 st->event_path, st->width, st->height, st->rotation,
                 st->mouse_enabled ? st->mouse_path : "off",
                 st->mouse_enabled ? (st->touch_mode ? "touch" : "passthrough") : "none",
                 st->mouse_enabled ? st->mouse_grabbed : 0,
                 cursor_mode_str(st->cursor_mode),
                 st->idle_hide_ms / 1000,
                 st->vp_x0, st->vp_y0, st->vp_x1, st->vp_y1,
                 coord_mode_str(st->coord_direct));
        send_reply(client_fd, resp);
        return 1;
    }
    if (cmd == 'X') {
        if (!st->mouse_enabled) {
            send_reply(client_fd, "ERR mouse_off\n");
            return 1;
        }
        toggle_mouse_mode(st);
        char resp[128];
        snprintf(resp, sizeof(resp), "OK mode=%s grabbed=%d\n",
                 st->touch_mode ? "touch" : "passthrough", st->mouse_grabbed);
        send_reply(client_fd, resp);
        return 1;
    }
    if (cmd == 'Z') {
        st->last_activity_ms = now_ms();
        overlay_send_pos(st, 'T', (int)llround(st->cur_px), (int)llround(st->cur_py), st->touch_down);
        send_reply(client_fd, "OK\n");
        return 1;
    }
    if (cmd == 'Q') {
        send_reply(client_fd, "OK BYE\n");
        return 0;
    }
    if (cmd == 'D') {
        double nx = 0.0, ny = 0.0;
        if (sscanf(p + 1, "%lf %lf", &nx, &ny) != 2) {
            send_reply(client_fd, "ERR usage: D <nx> <ny>\n");
            return 1;
        }
        touch_down_at(st, nx, ny);
        send_reply(client_fd, "OK\n");
        return 1;
    }
    if (cmd == 'M') {
        double nx = 0.0, ny = 0.0;
        if (sscanf(p + 1, "%lf %lf", &nx, &ny) != 2) {
            send_reply(client_fd, "ERR usage: M <nx> <ny>\n");
            return 1;
        }
        touch_move_to(st, nx, ny);
        send_reply(client_fd, "OK\n");
        return 1;
    }
    if (cmd == 'U') {
        double nx = 0.0, ny = 0.0;
        if (sscanf(p + 1, "%lf %lf", &nx, &ny) == 2) {
            if (st->touch_down) {
                touch_move_to(st, nx, ny);
            } else {
                st->cur_nx = clamp01(nx);
                st->cur_ny = clamp01(ny);
            }
        }
        touch_up(st);
        send_reply(client_fd, "OK\n");
        return 1;
    }
    if (cmd == 'T') {
        double nx = 0.0, ny = 0.0;
        int ms = 40;
        int n = sscanf(p + 1, "%lf %lf %d", &nx, &ny, &ms);
        if (n < 2) {
            send_reply(client_fd, "ERR usage: T <nx> <ny> [ms]\n");
            return 1;
        }
        perform_tap(st, nx, ny, ms);
        send_reply(client_fd, "OK\n");
        return 1;
    }
    if (cmd == 'S') {
        double x1 = 0.0, y1 = 0.0, x2 = 0.0, y2 = 0.0;
        int steps = 10, ms = 120;
        int n = sscanf(p + 1, "%lf %lf %lf %lf %d %d", &x1, &y1, &x2, &y2, &steps, &ms);
        if (n < 4) {
            send_reply(client_fd, "ERR usage: S <x1> <y1> <x2> <y2> [steps] [ms]\n");
            return 1;
        }
        perform_swipe(st, x1, y1, x2, y2, steps, ms);
        send_reply(client_fd, "OK\n");
        return 1;
    }
    if (cmd == 'W') {
        double delta = 0.0;
        if (sscanf(p + 1, "%lf", &delta) != 1) {
            send_reply(client_fd, "ERR usage: W <delta>\n");
            return 1;
        }
        double span = delta * 0.08;
        if (span > 0.35) span = 0.35;
        if (span < -0.35) span = -0.35;
        double y1 = st->cur_ny;
        double y2 = clamp01(y1 + span);
        perform_swipe(st, st->cur_nx, y1, st->cur_nx, y2, 6, 60);
        send_reply(client_fd, "OK\n");
        return 1;
    }
    if (cmd == 'R') {
        int rot = 0;
        if (sscanf(p + 1, "%d", &rot) != 1 || (rot != 0 && rot != 90 && rot != 180 && rot != 270)) {
            send_reply(client_fd, "ERR usage: R <0|90|180|270>\n");
            return 1;
        }
        st->rotation = rot;
        if (st->overlay_visible || st->touch_down) {
            overlay_send_pos(st, 'P', (int)llround(st->cur_px), (int)llround(st->cur_py),
                             st->touch_down ? 1 : 0);
        }
        send_reply(client_fd, "OK\n");
        return 1;
    }

    send_reply(client_fd, "ERR unknown_cmd\n");
    return 1;
}

static uint16_t parse_bus(const char *s) {
    if (strcmp(s, "i2c") == 0) return BUS_I2C;
    if (strcmp(s, "usb") == 0) return BUS_USB;
    if (strcmp(s, "virtual") == 0) return BUS_VIRTUAL;
    return 0;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [--name generic-touchscreen] [--width 1080] [--height 2640] "
            "[--bus i2c|usb|virtual] [--port 39393] [--rotation 0|90|180|270] "
            "[--mouse off|auto|/dev/input/eventN] [--sensitivity 1.5] "
            "[--viewport x0,y0,x1,y1] [--auto-rot] "
            "[--rotation-file /path/from/VTouchCursor] "
            "[--coords auto|system|direct] "
            "[--cursor overlay|stylus|both] [--cursor-port 39394] [--idle-hide 5] "
            "[--start-mode touch|passthrough]\n",
            prog);
}

int main(int argc, char **argv) {
    const char *name = "generic-touchscreen";
    int width = 1080;
    int height = 2640;
    uint16_t bus = BUS_I2C;
    const char *bus_str = "i2c";
    int port = 39393;
    int rotation = 0;
    int auto_rot = 0;
    const char *rotation_file = "";
    CoordConfig coord_config = COORD_CONFIG_AUTO;
    const char *mouse_spec = "off";
    double sensitivity = 1.5;
    int has_viewport = 0;
    int vp_x0 = 0, vp_y0 = 0, vp_x1 = 0, vp_y1 = 0;
    CursorMode cursor_mode = CURSOR_MODE_OVERLAY;
    int cursor_port = 39394;
    int idle_hide_sec = 5;
    int start_mode_touch = 1;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) {
            name = argv[++i];
        } else if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            width = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            height = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--bus") == 0 && i + 1 < argc) {
            bus_str = argv[++i];
            bus = parse_bus(bus_str);
            if (bus == 0) {
                fprintf(stderr, "Invalid --bus: %s\n", bus_str);
                return 2;
            }
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--rotation") == 0 && i + 1 < argc) {
            rotation = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--mouse") == 0 && i + 1 < argc) {
            mouse_spec = argv[++i];
        } else if (strcmp(argv[i], "--sensitivity") == 0 && i + 1 < argc) {
            sensitivity = atof(argv[++i]);
        } else if (strcmp(argv[i], "--viewport") == 0 && i + 1 < argc) {
            if (sscanf(argv[++i], "%d,%d,%d,%d", &vp_x0, &vp_y0, &vp_x1, &vp_y1) != 4) {
                fprintf(stderr, "Invalid --viewport format (expected x0,y0,x1,y1)\n");
                return 2;
            }
            has_viewport = 1;
        } else if (strcmp(argv[i], "--auto-rot") == 0) {
            auto_rot = 1;
        } else if (strcmp(argv[i], "--rotation-file") == 0 && i + 1 < argc) {
            rotation_file = argv[++i];
        } else if (strcmp(argv[i], "--coords") == 0 && i + 1 < argc) {
            const char *cm = argv[++i];
            if (strcmp(cm, "auto") == 0) coord_config = COORD_CONFIG_AUTO;
            else if (strcmp(cm, "system") == 0) coord_config = COORD_CONFIG_SYSTEM;
            else if (strcmp(cm, "direct") == 0) coord_config = COORD_CONFIG_DIRECT;
            else {
                fprintf(stderr, "Invalid --coords: %s (expected auto|system|direct)\n", cm);
                return 2;
            }
        } else if (strcmp(argv[i], "--cursor") == 0 && i + 1 < argc) {
            const char *cm = argv[++i];
            if (strcmp(cm, "overlay") == 0) cursor_mode = CURSOR_MODE_OVERLAY;
            else if (strcmp(cm, "stylus") == 0) cursor_mode = CURSOR_MODE_STYLUS;
            else if (strcmp(cm, "both") == 0) cursor_mode = CURSOR_MODE_BOTH;
            else {
                fprintf(stderr, "Invalid --cursor: %s (expected overlay|stylus|both)\n", cm);
                return 2;
            }
        } else if (strcmp(argv[i], "--cursor-port") == 0 && i + 1 < argc) {
            cursor_port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--idle-hide") == 0 && i + 1 < argc) {
            idle_hide_sec = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--start-mode") == 0 && i + 1 < argc) {
            const char *sm = argv[++i];
            if (strcmp(sm, "touch") == 0) start_mode_touch = 1;
            else if (strcmp(sm, "passthrough") == 0) start_mode_touch = 0;
            else {
                fprintf(stderr, "Invalid --start-mode: %s (expected touch|passthrough)\n", sm);
                return 2;
            }
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            print_usage(argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            print_usage(argv[0]);
            return 2;
        }
    }

    if (width < 2 || height < 2 || port <= 0 || port > 65535 ||
        cursor_port <= 0 || cursor_port > 65535 || sensitivity <= 0.0 ||
        idle_hide_sec < 0 || idle_hide_sec > 3600 ||
        (rotation != 0 && rotation != 90 && rotation != 180 && rotation != 270)) {
        fprintf(stderr, "Invalid parameters: width=%d height=%d port=%d cursor_port=%d idle_hide=%d rotation=%d sens=%.3f\n",
                width, height, port, cursor_port, idle_hide_sec, rotation, sensitivity);
        return 2;
    }

    if (!has_viewport) {
        vp_x0 = 0;
        vp_y0 = 0;
        vp_x1 = width;
        vp_y1 = height;
    }
    if (vp_x0 < 0 || vp_y0 < 0 || vp_x1 > width || vp_y1 > height || vp_x1 - vp_x0 < 2 || vp_y1 - vp_y0 < 2) {
        fprintf(stderr, "Invalid viewport %d,%d,%d,%d for %dx%d\n", vp_x0, vp_y0, vp_x1, vp_y1, width, height);
        return 2;
    }

    install_signal_handlers();

    VTouchState st;
    memset(&st, 0, sizeof(st));
    st.uinput_fd = -1;
    st.cursor_fd = -1;
    st.mouse_fd = -1;
    st.udp_fd = -1;
    st.touch_probe_fd = -1;
    st.width = width;
    st.height = height;
    st.max_x = width - 1;
    st.max_y = height - 1;
    st.vp_x0 = vp_x0;
    st.vp_y0 = vp_y0;
    st.vp_x1 = vp_x1;
    st.vp_y1 = vp_y1;
    st.rotation = rotation;
    st.auto_rot = auto_rot;
    st.coord_config = coord_config;
    st.coord_direct = (coord_config == COORD_CONFIG_DIRECT) ? 1 : 0;
    snprintf(st.rotation_file, sizeof(st.rotation_file), "%s", rotation_file);
    st.cursor_mode = cursor_mode;
    st.cursor_port = cursor_port;
    st.idle_hide_ms = idle_hide_sec * 1000;
    st.last_activity_ms = now_ms();
    st.cur_nx = 0.5;
    st.cur_ny = 0.5;
    st.sensitivity = sensitivity;
    if (st.coord_direct) {
        st.cur_px = 0.5 * (double)(width - 1);
        st.cur_py = 0.5 * (double)(height - 1);
    } else {
        st.cur_px = 0.5 * (double)(vp_x0 + vp_x1 - 1);
        st.cur_py = 0.5 * (double)(vp_y0 + vp_y1 - 1);
    }
    snprintf(st.cursor_event_path, sizeof(st.cursor_event_path), "none");
    snprintf(st.mouse_path, sizeof(st.mouse_path), "off");

    if (st.auto_rot) {
        int deg = st.rotation;
        if (read_rotation_file(st.rotation_file, &deg) == 0) {
            st.rotation = deg;
        }
        st.last_rot_check_ms = now_ms();
    }

    init_udp_cursor(&st);

    if (create_uinput_touch(&st, name, bus) < 0) {
        if (st.udp_fd >= 0) close(st.udp_fd);
        return 1;
    }
    init_coord_probe(&st);

    if (strcmp(mouse_spec, "off") != 0) {
        int need_stylus = (st.cursor_mode == CURSOR_MODE_STYLUS || st.cursor_mode == CURSOR_MODE_BOTH);
        if (need_stylus && create_uinput_cursor(&st) < 0) {
            if (st.cursor_fd >= 0) {
                ioctl(st.cursor_fd, UI_DEV_DESTROY);
                close(st.cursor_fd);
            }
            if (st.udp_fd >= 0) close(st.udp_fd);
            ioctl(st.uinput_fd, UI_DEV_DESTROY);
            close(st.uinput_fd);
            return 1;
        }
        snprintf(st.mouse_spec, sizeof(st.mouse_spec), "%s", mouse_spec);
        st.mouse_enabled = 1;
        st.touch_mode = start_mode_touch;
        st.mouse_grabbed = 0;
        st.last_mouse_scan_ms = now_ms();
        if (open_and_grab_mouse(&st, st.mouse_spec, 1) == 0) {
            if (st.touch_mode) {
                int init_px = (int)llround(st.cur_px);
                int init_py = (int)llround(st.cur_py);
                hover_show_at(&st, init_px, init_py);
                overlay_send_pos(&st, 'T', init_px, init_py, 0);
            }
        } else {
            snprintf(st.mouse_path, sizeof(st.mouse_path), "waiting");
        }
    }

    int srv_fd = create_listen_socket(port);
    if (srv_fd < 0) {
        if (st.mouse_fd >= 0) {
            if (st.mouse_grabbed) ioctl(st.mouse_fd, EVIOCGRAB, 0);
            close(st.mouse_fd);
        }
        if (st.cursor_fd >= 0) {
            ioctl(st.cursor_fd, UI_DEV_DESTROY);
            close(st.cursor_fd);
        }
        if (st.udp_fd >= 0) close(st.udp_fd);
        ioctl(st.uinput_fd, UI_DEV_DESTROY);
        close(st.uinput_fd);
        return 1;
    }

    printf("VTOUCH_READY name=%s bus=%s(0x%02x) size=%dx%d max=(%d,%d) vp=%d,%d,%d,%d coords=%s rot=%d auto_rot=%d "
           "cursor_mode=%s cursor_port=%d idle_hide=%d event=%s mouse=%s mode=%s grabbed=%d cursor=%s sens=%.2f listen=127.0.0.1:%d pid=%d\n",
           name, bus_str, bus, st.width, st.height, st.max_x, st.max_y,
           st.vp_x0, st.vp_y0, st.vp_x1, st.vp_y1, coord_mode_str(st.coord_direct),
           st.rotation, st.auto_rot,
           cursor_mode_str(st.cursor_mode), st.cursor_port, st.idle_hide_ms / 1000,
           st.event_path, st.mouse_path,
           st.mouse_enabled ? (st.touch_mode ? "touch" : "passthrough") : "none",
           st.mouse_enabled ? st.mouse_grabbed : 0,
           st.cursor_event_path,
           st.sensitivity, port, (int)getpid());
    fflush(stdout);

    int client_fd = -1;
    char buf[4096];
    size_t used = 0;

    while (g_running) {
        struct pollfd pfds[3];
        int nfds = 0;
        int idx_srv = -1;
        int idx_cli = -1;
        int idx_mouse = -1;

        idx_srv = nfds++;
        pfds[idx_srv].fd = srv_fd;
        pfds[idx_srv].events = POLLIN;
        pfds[idx_srv].revents = 0;

        if (client_fd >= 0) {
            idx_cli = nfds++;
            pfds[idx_cli].fd = client_fd;
            pfds[idx_cli].events = POLLIN;
            pfds[idx_cli].revents = 0;
        }

        if (st.mouse_fd >= 0) {
            idx_mouse = nfds++;
            pfds[idx_mouse].fd = st.mouse_fd;
            pfds[idx_mouse].events = POLLIN;
            pfds[idx_mouse].revents = 0;
        }

        int poll_timeout = 250;
        long long tnow = now_ms();
        if (st.pointer_dirty) {
            long long wait = POINTER_EMIT_INTERVAL_MS - (tnow - st.last_pointer_emit_ms);
            if (wait < 1) wait = 1;
            if (wait < poll_timeout) poll_timeout = (int)wait;
        }
        if (st.overlay_pending) {
            long long wait = OVERLAY_EMIT_INTERVAL_MS - (tnow - st.last_overlay_emit_ms);
            if (wait < 1) wait = 1;
            if (wait < poll_timeout) poll_timeout = (int)wait;
        }

        int pr = poll(pfds, (nfds_t)nfds, poll_timeout);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }

        if (idx_mouse >= 0 && (pfds[idx_mouse].revents & (POLLERR | POLLHUP | POLLNVAL))) {
            detach_mouse_device(&st);
        } else if (idx_mouse >= 0 && (pfds[idx_mouse].revents & POLLIN)) {
            handle_mouse_events(&st);
        }

        if (idx_cli >= 0 && (pfds[idx_cli].revents & (POLLIN | POLLERR | POLLHUP))) {
            ssize_t n = recv(client_fd, buf + used, sizeof(buf) - 1 - used, 0);
            if (n <= 0) {
                if (st.touch_down && !st.left_down) {
                    touch_up(&st);
                }
                close(client_fd);
                client_fd = -1;
                used = 0;
            } else {
                used += (size_t)n;
                buf[used] = '\0';
                int keep_open = 1;
                char *start = buf;
                char *nl = NULL;
                while ((nl = strchr(start, '\n')) != NULL) {
                    *nl = '\0';
                    if (!process_line(&st, client_fd, start)) {
                        keep_open = 0;
                        break;
                    }
                    start = nl + 1;
                }
                if (!keep_open) {
                    if (st.touch_down && !st.left_down) {
                        touch_up(&st);
                    }
                    close(client_fd);
                    client_fd = -1;
                    used = 0;
                } else {
                    size_t rem = strlen(start);
                    if (rem > 0 && start != buf) {
                        memmove(buf, start, rem);
                    }
                    used = rem;
                    if (used >= sizeof(buf) - 1) {
                        used = 0;
                    }
                }
            }
        }

        if (idx_srv >= 0 && (pfds[idx_srv].revents & POLLIN)) {
            int new_fd = accept(srv_fd, NULL, NULL);
            if (new_fd >= 0) {
                if (client_fd >= 0) {
                    if (st.touch_down && !st.left_down) {
                        touch_up(&st);
                    }
                    close(client_fd);
                }
                client_fd = new_fd;
                used = 0;
                int yes = 1;
                setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
            }
        }

        if (st.mouse_enabled && st.mouse_fd < 0) {
            long long now = now_ms();
            if (now - st.last_mouse_scan_ms >= 500) {
                st.last_mouse_scan_ms = now;
                if (open_and_grab_mouse(&st, st.mouse_spec, 1) == 0) {
                    printf("MOUSE_CONNECTED path=%s mode=%s grabbed=%d\n",
                           st.mouse_path, st.touch_mode ? "touch" : "passthrough", st.mouse_grabbed);
                    fflush(stdout);
                    if (st.touch_mode) {
                        st.last_activity_ms = now_ms();
                        int px = (int)llround(st.cur_px);
                        int py = (int)llround(st.cur_py);
                        hover_show_at(&st, px, py);
                        overlay_send_pos(&st, 'T', px, py, 0);
                    }
                }
            }
        }

        if (st.mouse_enabled && st.touch_mode && st.idle_hide_ms > 0 &&
            !st.left_down && !st.touch_down &&
            (st.overlay_visible || st.cursor_visible)) {
            if (now_ms() - st.last_activity_ms >= (long long)st.idle_hide_ms) {
                hover_hide(&st);
                overlay_hide(&st);
            }
        }

        probe_coord_mode(&st, 0);
        refresh_orientation_if_needed(&st, 0);
        maybe_emit_mouse_motion(&st);
        overlay_flush_pending(&st);
    }

    if (client_fd >= 0) {
        close(client_fd);
    }
    if (st.touch_down) {
        touch_up(&st);
    }
    if (st.cursor_visible) {
        hover_hide(&st);
    }
    overlay_hide(&st);
    if (st.udp_fd >= 0) {
        close(st.udp_fd);
    }
    close(srv_fd);
    if (st.mouse_fd >= 0) {
        if (st.mouse_grabbed) {
            ioctl(st.mouse_fd, EVIOCGRAB, 0);
            st.mouse_grabbed = 0;
        }
        close(st.mouse_fd);
    }
    if (st.cursor_fd >= 0) {
        ioctl(st.cursor_fd, UI_DEV_DESTROY);
        close(st.cursor_fd);
    }
    if (st.touch_probe_fd >= 0) {
        close(st.touch_probe_fd);
    }
    ioctl(st.uinput_fd, UI_DEV_DESTROY);
    close(st.uinput_fd);

    printf("VTOUCH_STOPPED event=%s\n", st.event_path);
    fflush(stdout);
    return 0;
}
