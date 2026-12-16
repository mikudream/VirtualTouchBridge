#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define BITS_PER_LONG (sizeof(unsigned long) * 8)
#define NBITS(x) ((((x) - 1) / BITS_PER_LONG) + 1)
#define TEST_BIT(bit, arr) (((arr)[(bit) / BITS_PER_LONG] >> ((bit) % BITS_PER_LONG)) & 1UL)

static volatile sig_atomic_t g_running = 1;

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static long long now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static const char *abs_code_name(uint16_t code) {
    switch (code) {
        case ABS_MT_SLOT: return "ABS_MT_SLOT";
        case ABS_MT_TOUCH_MAJOR: return "ABS_MT_TOUCH_MAJOR";
        case ABS_MT_TOUCH_MINOR: return "ABS_MT_TOUCH_MINOR";
        case ABS_MT_WIDTH_MAJOR: return "ABS_MT_WIDTH_MAJOR";
        case ABS_MT_POSITION_X: return "ABS_MT_POSITION_X";
        case ABS_MT_POSITION_Y: return "ABS_MT_POSITION_Y";
        case ABS_MT_TRACKING_ID: return "ABS_MT_TRACKING_ID";
        case ABS_X: return "ABS_X";
        case ABS_Y: return "ABS_Y";
        default: return "ABS_OTHER";
    }
}

static const char *key_code_name(uint16_t code) {
    switch (code) {
        case BTN_TOUCH: return "BTN_TOUCH";
        case BTN_TOOL_FINGER: return "BTN_TOOL_FINGER";
        default: return "KEY_OTHER";
    }
}

static int find_matching_event(const char *substr, char *out_path, size_t out_sz) {
    DIR *dir = opendir("/dev/input");
    if (!dir) {
        fprintf(stderr, "opendir(/dev/input) failed: %s\n", strerror(errno));
        return -1;
    }

    struct dirent *ent;
    int best_idx = -1;
    char best_path[128] = {0};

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

        if (strstr(name, substr) == NULL) {
            close(fd);
            continue;
        }

        unsigned long absbits[NBITS(ABS_MAX + 1)];
        memset(absbits, 0, sizeof(absbits));
        if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) < 0) {
            close(fd);
            continue;
        }

        if (!TEST_BIT(ABS_MT_POSITION_X, absbits) || !TEST_BIT(ABS_MT_POSITION_Y, absbits)) {
            close(fd);
            continue;
        }

        if (best_idx < 0 || idx < best_idx) {
            best_idx = idx;
            snprintf(best_path, sizeof(best_path), "%s", path);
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

static void print_device_info(int fd, const char *path) {
    char name[256];
    memset(name, 0, sizeof(name));
    ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name);

    struct input_id id;
    memset(&id, 0, sizeof(id));
    ioctl(fd, EVIOCGID, &id);

    unsigned long propbits[NBITS(INPUT_PROP_MAX + 1)];
    memset(propbits, 0, sizeof(propbits));
    ioctl(fd, EVIOCGPROP(sizeof(propbits)), propbits);

    int has_direct = TEST_BIT(INPUT_PROP_DIRECT, propbits) ? 1 : 0;
    int has_pointer = TEST_BIT(INPUT_PROP_POINTER, propbits) ? 1 : 0;

    struct input_absinfo abs_x, abs_y, abs_slot, abs_tid;
    memset(&abs_x, 0, sizeof(abs_x));
    memset(&abs_y, 0, sizeof(abs_y));
    memset(&abs_slot, 0, sizeof(abs_slot));
    memset(&abs_tid, 0, sizeof(abs_tid));
    ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &abs_x);
    ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &abs_y);
    ioctl(fd, EVIOCGABS(ABS_MT_SLOT), &abs_slot);
    ioctl(fd, EVIOCGABS(ABS_MT_TRACKING_ID), &abs_tid);

    printf("MATCH path=%s name=\"%s\" bus=0x%04x vendor=0x%04x product=0x%04x "
           "direct=%d pointer=%d x=[%d..%d] y=[%d..%d] slot=[%d..%d] tid=[%d..%d]\n",
           path, name, id.bustype, id.vendor, id.product,
           has_direct, has_pointer,
           abs_x.minimum, abs_x.maximum,
           abs_y.minimum, abs_y.maximum,
           abs_slot.minimum, abs_slot.maximum,
           abs_tid.minimum, abs_tid.maximum);
    fflush(stdout);
}

int main(int argc, char **argv) {
    const char *name_substr = "generic-touchscreen";
    int grab = 0;
    int timeout_sec = 5;
    int max_events = 100;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--name") == 0 && i + 1 < argc) {
            name_substr = argv[++i];
        } else if (strcmp(argv[i], "--grab") == 0) {
            grab = 1;
        } else if (strcmp(argv[i], "--timeout") == 0 && i + 1 < argc) {
            timeout_sec = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--max-events") == 0 && i + 1 < argc) {
            max_events = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            fprintf(stderr, "Usage: %s [--name substr] [--grab] [--timeout sec] [--max-events n]\n", argv[0]);
            return 0;
        } else {
            fprintf(stderr, "Unknown argument: %s\n", argv[i]);
            return 2;
        }
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    char path[128];
    if (find_matching_event(name_substr, path, sizeof(path)) < 0) {
        fprintf(stderr, "NO_MATCH name_substr=\"%s\"\n", name_substr);
        return 1;
    }

    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        fprintf(stderr, "OPEN_FAIL path=%s errno=%d (%s)\n", path, errno, strerror(errno));
        return 1;
    }

    print_device_info(fd, path);

    if (grab) {
        if (ioctl(fd, EVIOCGRAB, 1) < 0) {
            fprintf(stderr, "GRAB_FAIL path=%s errno=%d (%s)\n", path, errno, strerror(errno));
            close(fd);
            return 3;
        }
        printf("GRAB_OK path=%s\n", path);
        fflush(stdout);
    }

    long long deadline = now_ms() + (long long)timeout_sec * 1000LL;
    int total_events = 0;
    int syn_count = 0;

    while (g_running && total_events < max_events) {
        long long rem = deadline - now_ms();
        if (rem <= 0) {
            break;
        }
        int wait_ms = (rem > 250) ? 250 : (int)rem;

        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int pr = poll(&pfd, 1, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            continue;
        }

        struct input_event evs[32];
        ssize_t rd = read(fd, evs, sizeof(evs));
        if (rd < 0) {
            if (errno == EAGAIN || errno == EINTR) continue;
            break;
        }

        int count = (int)(rd / (ssize_t)sizeof(struct input_event));
        for (int i = 0; i < count && total_events < max_events; i++) {
            struct input_event *ev = &evs[i];
            total_events++;
            if (ev->type == EV_SYN) {
                syn_count++;
                printf("EV [%ld.%06ld] EV_SYN %s value=%d\n",
                       (long)ev->time.tv_sec, (long)ev->time.tv_usec,
                       (ev->code == SYN_REPORT) ? "SYN_REPORT" : "SYN_OTHER",
                       ev->value);
            } else if (ev->type == EV_ABS) {
                printf("EV [%ld.%06ld] EV_ABS %s(%u) value=%d\n",
                       (long)ev->time.tv_sec, (long)ev->time.tv_usec,
                       abs_code_name(ev->code), ev->code, ev->value);
            } else if (ev->type == EV_KEY) {
                printf("EV [%ld.%06ld] EV_KEY %s(%u) value=%d\n",
                       (long)ev->time.tv_sec, (long)ev->time.tv_usec,
                       key_code_name(ev->code), ev->code, ev->value);
            } else {
                printf("EV [%ld.%06ld] type=%u code=%u value=%d\n",
                       (long)ev->time.tv_sec, (long)ev->time.tv_usec,
                       ev->type, ev->code, ev->value);
            }
            fflush(stdout);
        }
    }

    if (grab) {
        ioctl(fd, EVIOCGRAB, 0);
        printf("GRAB_RELEASED path=%s\n", path);
    }
    printf("SUMMARY total_events=%d syn_reports=%d\n", total_events, syn_count);
    fflush(stdout);
    close(fd);
    return 0;
}
