// Wayland has no global click event, by design. clot reads button events from
// mouse and touchpad nodes when the user has opted in (packaging/70-clot-mouse.rules).
// Anything that can type is refused, even if its node happens to be readable.
#include "clot.h"
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>

typedef struct { int fd; bool pad; int x, y, x0, y0, span; double down; bool moved; } Device;
struct Input { Device dev[16]; int count; };

#define BIT(a, n) ((a)[(n) / 8] >> ((n) % 8) & 1)

Input *InputOpen(void) {
    Input *in = g_new0(Input, 1);
    for (int i = 0; i < 64 && in->count < 16; i++) {
        char path[32];
        g_snprintf(path, sizeof path, "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) continue;
        uint8_t keys[KEY_MAX / 8 + 1] = {0};
        ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys);
        bool types = BIT(keys, KEY_A) || BIT(keys, KEY_SPACE) || BIT(keys, KEY_ENTER);
        if (types || !BIT(keys, BTN_LEFT)) {
            close(fd);
            continue;
        }
        Device *d = &in->dev[in->count++];
        *d = (Device){.fd = fd, .pad = BIT(keys, BTN_TOOL_FINGER)};
        struct input_absinfo abs = {0};
        if (d->pad && ioctl(fd, EVIOCGABS(ABS_X), &abs) == 0) d->span = abs.maximum - abs.minimum;
    }
    return in;
}

int InputCount(Input *in) { return in ? in->count : 0; }

bool InputClicked(Input *in) {
    bool clicked = false;
    for (int i = 0; in && i < in->count; i++) {
        Device *d = &in->dev[i];
        struct input_event e;
        while (read(d->fd, &e, sizeof e) == sizeof e) {
            if (e.type == EV_KEY && (e.code == BTN_LEFT || e.code == BTN_RIGHT) && e.value == 1) {
                clicked = true;
                d->moved = true; // a physical press is not also a tap
            } else if (d->pad && e.type == EV_ABS && (e.code == ABS_X || e.code == ABS_Y)) {
                int *now = e.code == ABS_X ? &d->x : &d->y, *from = e.code == ABS_X ? &d->x0 : &d->y0;
                *now = e.value;
                if (*from < 0) *from = e.value;
                if (abs(*now - *from) > d->span / 50) d->moved = true;
            } else if (d->pad && e.type == EV_KEY && e.code == BTN_TOUCH) {
                double t = e.input_event_sec + e.input_event_usec / 1e6;
                if (e.value) {
                    d->down = t;
                    d->x0 = d->y0 = -1;
                    d->moved = false;
                } else if (!d->moved && t - d->down < .18) {
                    clicked = true; // tap to click
                }
            } else if (d->pad && e.type == EV_KEY && e.code == BTN_TOOL_DOUBLETAP && e.value) {
                d->moved = true; // two fingers scroll
            }
        }
    }
    return clicked;
}

void InputClose(Input *in) {
    for (int i = 0; in && i < in->count; i++) close(in->dev[i].fd);
    g_free(in);
}
