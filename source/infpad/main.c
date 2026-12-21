// infpad 0.04: GoldHEN plugin, a pretend Infinity Base for Disney Infinity 3.0 on the PS4. The PC app picks the figures.
// Same idea as legopad: the game's own jump entries to libSceUsbd are pointed at the functions below once its USB code runs and no
// real base is there. Nothing at load, the library itself is never touched. Addresses are for CUSA01705 (checked first).
// Files in /data/infpad: base.txt (from the app: which figure is where), figures/*.bin (320 bytes each, the game saves in them),
// state.txt (to the app: lights, what is on), log.txt, start.txt (safety net). By PondStalker.

#include <Common.h>
#include <orbis/Usbd.h>

typedef int32_t s32;
typedef int64_t s64;
#define attr_module_hidden __attribute__((weak)) __attribute__((visibility("hidden")))
#define attr_public __attribute__((visibility("default")))
attr_public const char *g_pluginName = "infpad";
attr_public const char *g_pluginDesc = "Pretend Infinity Base for Disney Infinity";
attr_public const char *g_pluginAuth = "PondStalker";
attr_public uint32_t g_pluginVersion = 0x00000004;

static int g_fd = -1;
static uint64_t g_t0, g_base;

static void notify(const char *text) {
    OrbisNotificationRequest r;
    memset(&r, 0, sizeof r);
    r.type = NotificationRequest;
    r.useIconImageUri = 1;
    r.targetId = -1;
    strncpy(r.message, text, sizeof r.message - 1);
    strcpy(r.iconUri, "cxml://psnotification/tex_icon_system");
    sceKernelSendNotificationRequest(0, &r, sizeof r, 0);
}
static int readable(uint64_t a, int len) {
    void *s = 0, *e = 0;
    int32_t p = 0;
    if (!a || sceKernelQueryMemoryProtection((void *)a, &s, &e, &p) != 0) return 0;
    if (!(p & 1)) return 0;
    return (uint64_t)e >= a + len;
}

//TEST-BEGIN
#define DIR "/data/infpad/"
#ifndef GAPI
#define GAPI   // calling convention of the game (the PC test sets it)
#endif
// short lock; sleeps while waiting (threads of different priority use it)
static void lk(volatile char *l) { while (__atomic_test_and_set(l, __ATOMIC_ACQUIRE)) sceKernelUsleep(50); }
static void ulk(volatile char *l) { __atomic_clear(l, __ATOMIC_RELEASE); }

#define NO_FIGURE 0x80     // first byte of an answer about a figure that isn't there (the game checks for exactly this one after B4)

// ---------- log: kept in memory, written by the worker (the game's threads never wait for the disk) ----------
static char g_lb[32768];
static int g_ln, g_lost;
static volatile char g_llock, g_lock;
static void log_flush(void) {
    static char out[32768];
    lk(&g_llock);
    int n = g_ln;
    if (n) memcpy(out, g_lb, n);
    g_ln = 0;
    ulk(&g_llock);
    if (n && g_fd >= 0) sceKernelWrite(g_fd, out, n);
    if (g_lost) { g_lost = 0; if (g_fd >= 0) sceKernelWrite(g_fd, "(lines lost)\n", 13); }
}
static void logw(const char *fmt, ...) {
    char line[400];
    uint64_t us = sceKernelGetProcessTime() - g_t0;
    int n = snprintf(line, sizeof line, "%6lu.%03lu ", (unsigned long)(us / 1000000), (unsigned long)((us / 1000) % 1000));
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(line + n, sizeof line - n, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof line - 2) n = sizeof line - 2;
    line[n++] = '\n';
    lk(&g_llock);
    if (g_ln + n <= (int)sizeof g_lb) { memcpy(g_lb + g_ln, line, n); g_ln += n; } else g_lost++;
    ulk(&g_llock);
}
static void hexs(char *out, const uint8_t *p, int len) {
    static const char H[] = "0123456789abcdef";
    int o = 0;
    for (int i = 0; i < len; i++) { out[o++] = H[p[i] >> 4]; out[o++] = H[p[i] & 15]; out[o++] = ' '; }
    out[o] = 0;
}
static int put_file(const char *path, const void *p, int n, int keep) {      // keep: on disk before it takes the old one's place
    char tmp[200];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int fd = sceKernelOpen(tmp, 0x0001 | 0x0200 | 0x0400, 0777), w = -1;
    if (fd >= 0) { w = (int)sceKernelWrite(fd, p, n); if (keep) sceKernelFsync(fd); sceKernelClose(fd); }
    return w == n && sceKernelRename(tmp, path) == 0;
}
static int get_file(const char *path, void *p, int max) {
    int fd = sceKernelOpen(path, 0, 0), n = -1;
    if (fd >= 0) { n = (int)sceKernelRead(fd, p, max); sceKernelClose(fd); }
    return n;
}

// ---------- the figures ----------
#define NT 9               // places: 0-2 the hexagon spot (play set or up to 3 hexagon discs), 3 player 1, 4-5 the discs under it, 6 player 2, 7-8 its discs
#define TAG 320            // Mifare Mini: 20 blocks of 16 bytes
typedef struct {
    int on;
    uint8_t img[TAG];
    volatile int dirty;    // the game wrote to it
    int writes;
    char file[64], name[64];
} Fig;
static Fig g_fig[NT];      // the game calls a figure by its place in this list
static uint64_t g_off_at[NT];
static int spot(int i) { return i / 3 + 1; }         // 1 hexagon, 2 player 1 (left), 3 player 2 (right)

static uint32_t rol(uint32_t v, int n) { return v << n | v >> (32 - n); }
// numbers travel as 8 bytes: 32 of the 64 bits are the number (last bit first), the rest is noise
#define MIX 0x8E55AA1B3999E8AAull
static uint32_t unmix(const uint8_t *p) {
    uint64_t v = 0, m = MIX;
    uint32_t r = 0;
    for (int i = 0; i < 8; i++) v = v << 8 | p[i];
    for (int i = 0; i < 64; i++, v >>= 1, m <<= 1) if (m >> 63) r = r << 1 | (v & 1);
    return r;
}
static void mix(uint8_t *p, uint32_t n) {
    uint64_t v = 0, m = MIX;
    for (int i = 0; i < 64; i++, m >>= 1) { v <<= 1; if (m & 1) { v |= n & 1; n >>= 1; } }
    for (int i = 0; i < 8; i++) p[i] = v >> (56 - 8 * i);
}

// ---------- reports waiting for the game ----------
#define NQ 64
static uint8_t g_q[NQ][32];
static int g_qh, g_qt;                               // under g_lock
static void push(const uint8_t *r) {
    int n = (g_qt + 1) % NQ;
    if (n == g_qh) return;                           // full: cannot happen in practice (64 waiting)
    memcpy(g_q[g_qt], r, 32);
    g_qt = n;
}
static void answer(uint8_t type, uint8_t seq, const uint8_t *p, int n) {   // AA <len> <seq> <payload> <sum>
    uint8_t r[32];
    memset(r, 0, sizeof r);
    r[0] = type; r[1] = n + 1; r[2] = seq;
    memcpy(r + 3, p, n);
    for (int i = 0; i < n + 3; i++) r[n + 3] += r[i];
    push(r);
}
static void fig_event(int i, int off) {              // AB 04 <spot> 09 <place> <0 put on, 1 taken off> <sum>
    const uint8_t p[3] = {0x09, i, off};
    answer(0xAB, spot(i), p, 3);
}

// ---------- the base itself ----------
typedef struct { uint8_t mode, r, g, b, a[3]; } Light;   // mode 0 color, 2 fade (time, count), 3 flash (on, off, count)
static Light g_light[3];
static volatile int g_lchange, g_opens, g_cmds;
static volatile int g_awake;                             // 1 the game said hello, 2 number game done, 3 it knows which figures are there
static volatile uint64_t g_awake_at;
static uint32_t g_rng[4];
static uint32_t rng(void) {
    uint32_t *x = g_rng, e = x[0] - rol(x[1], 27);
    x[0] = x[1] ^ rol(x[2], 17);
    x[1] = x[2] + x[3];
    x[2] = x[3] + e;
    x[3] = e + x[0];
    return x[3];
}
static void light(int sp, uint8_t mode, const uint8_t *rgb, uint8_t a, uint8_t b, uint8_t c) {
    for (int i = 0; i < 3; i++) if (!sp || sp == i + 1) g_light[i] = (Light){mode, rgb[0], rgb[1], rgb[2], {a, b, c}};
    g_lchange++;
}
static void command(const uint8_t *d, int len) {     // a message from the game (called under g_lock): FF <len> <command> <seq> <payload> <sum>
    static int logged;
    uint8_t p[24], sum = 0;
    if (len > 32) len = 32;
    if (len < 5 || d[0] != 0xFF || d[1] < 2 || d[1] + 2 >= len) {
        if (logged < 5000 && d[0]) { char hx[3 * 16 + 1]; hexs(hx, d, len < 16 ? len : 16); logged++; logw("game: odd message (%d) %s", len, hx); }
        return;
    }
    int n = d[1] - 2;                                // payload length
    for (int i = 0; i < d[1] + 2; i++) sum += d[i];
    int good = sum == d[d[1] + 2];
    uint8_t cmd = d[2], seq = d[3];
    const uint8_t *a = d + 4;
    if ((logged < 600 || (cmd & 0xf0) == 0x80 || !good) && logged < 5000) {
        char hx[3 * 32 + 1];
        hexs(hx, d, d[1] + 3);
        logged++;
        logw("game: %s%s", hx, good ? "" : " (bad sum)");
    }
    if (!good) return;
    g_cmds++;
    memset(p, 0, sizeof p);
    Fig *f = n >= 1 && a[0] < NT && g_fig[a[0]].on ? &g_fig[a[0]] : 0;
    int blk = n >= 3 && a[1] < 5 && a[2] < 3 ? a[1] * 4 + a[2] : 99;         // sector and part: who it is = 0,1 = block 1; 1,0 = 4; 3,1 = 13 ...
    if (!blk) blk = 1;                               // the serial's own block is never asked this way (and never written)
    switch (cmd) {
    case 0x80:                                       // hello -> who we are
        g_qh = g_qt = 0;
        answer(0xAA, seq, (const uint8_t *)"\x00\x0f\x01\x00\x03\x02\x09\x09\x43\x20\x32\x62\x36\x36\x4b\x34\x99\x67\x31\x93", 20);
        g_awake = 1;
        return;
    case 0x81:                                       // start of the number game: both sides count from the same number
        if (n < 8) return;
        g_rng[0] = 0xF1EA5EED; g_rng[1] = g_rng[2] = g_rng[3] = unmix(a);
        for (int i = 0; i < 23; i++) rng();
        break;
    case 0x83:                                       // next number, please
        mix(p, rng());
        answer(0xAA, seq, p, 8);
        if (g_awake == 1) { g_awake_at = sceKernelGetProcessTime(); g_awake = 2; }
        return;
    case 0x90: if (n >= 4) light(a[0], 0, a + 1, 0, 0, 0); break;
    case 0x92: if (n >= 6) light(a[0], 2, a + 3, a[1], a[2], 0); break;
    case 0x93: if (n >= 7) light(a[0], 3, a + 4, a[1], a[2], a[3]); break;
    case 0x91: {                                     // which color is that spot
        Light l = g_light[n >= 1 && a[0] >= 1 && a[0] <= 3 ? a[0] - 1 : 0];
        p[0] = l.r; p[1] = l.g; p[2] = l.b;
        answer(0xAA, seq, p, 3);
        return;
    }
    case 0x95: case 0x96: case 0x97: {               // all three spots at once: on, (times), color
        int k = cmd == 0x95 ? 4 : cmd == 0x96 ? 6 : 7;
        for (int i = 0; i < 3 && n >= k * (i + 1); i++) {
            const uint8_t *b = a + k * i;
            if (b[0]) light(i + 1, cmd == 0x95 ? 0 : cmd == 0x96 ? 2 : 3, b + k - 3, k > 4 ? b[1] : 0, k > 4 ? b[2] : 0, k > 6 ? b[3] : 0);
        }
        break;
    }
    case 0xB5: break;
    case 0xA1: {                                     // which figures are there
        int k = 0;
        for (int i = 0; i < NT; i++) if (g_fig[i].on) { p[k] = spot(i) << 4 | i; p[k + 1] = 0x09; k += 2; }
        answer(0xAA, seq, p, k);
        if (g_awake) g_awake = 3;
        return;
    }
    case 0xA2:                                       // read a block
        if (f && blk < TAG / 16) memcpy(p + 1, f->img + 16 * blk, 16);
        else p[0] = NO_FIGURE;
        answer(0xAA, seq, p, 17);
        return;
    case 0xA3:                                       // write a block
        if (n < 19) return;
        if (!f || blk >= TAG / 16) p[0] = NO_FIGURE;
        else {
            if (memcmp(f->img + 16 * blk, a + 3, 16) != 0) { memcpy(f->img + 16 * blk, a + 3, 16); f->dirty = 1; }
            if (blk == 1) logw("the game wrote WHO IT IS of %s", f->name);
            f->writes++;
        }
        answer(0xAA, seq, p, 1);
        return;
    case 0xB4:                                       // serial number
        if (f) memcpy(p + 1, f->img, 7);
        else p[0] = NO_FIGURE;
        answer(0xAA, seq, p, 8);
        return;
    default: logw("unknown command %02x", cmd); break;
    }
    answer(0xAA, seq, p, 0);                         // "ok"
}

// ---------- figures from the app ----------
// base.txt: "<1-9>=<file>|<name>" for every figure on the base, then "end"
typedef struct { int on; char file[64], name[64]; } Want;
static void parse_base(char *b, Want *w) {
    memset(w, 0, NT * sizeof *w);
    for (char *l = b, *e; l && *l; l = e) {
        e = strchr(l, '\n');
        if (e) *e++ = 0;
        char *c = strchr(l, '\r');
        if (c) *c = 0;
        if (l[0] < '1' || l[0] > '0' + NT || l[1] != '=') continue;
        Want *x = &w[l[0] - '1'];
        char *f = l + 2, *m = strchr(f, '|');
        if (!m) continue;
        *m++ = 0;
        if (!*f || strlen(f) >= sizeof x->file || strchr(f, '/') || strstr(f, "..")) continue;
        x->on = 1;
        strcpy(x->file, f);
        strncpy(x->name, m, sizeof x->name - 1);
    }
}
static void save_fig(int i) {
    uint8_t img[TAG];
    char path[128];
    Fig *t = &g_fig[i];
    lk(&g_lock);
    int d = t->dirty;
    t->dirty = 0;
    memcpy(img, t->img, TAG);
    ulk(&g_lock);
    if (!d) return;
    snprintf(path, sizeof path, DIR "figures/%s", t->file);
    if (put_file(path, img, TAG, 1)) logw("saved %s (%s)", t->file, t->name);
    else { t->dirty = 1; logw("could NOT save %s", t->file); }
}
#define OFF_US 300000      // a spot stays empty this long before the next figure goes on it
static void base_step(uint64_t now) {                // worker, every 0.1 s
    static char last[2048], buf[2048];
    static Want want[NT];
    static int have, bad[NT];
    int n = get_file(DIR "base.txt", buf, sizeof buf - 1);
    if (n >= 0) {
        buf[n] = 0;
        if ((strstr(buf, "\nend") || !strncmp(buf, "end", 3)) && strcmp(buf, last) != 0) { strcpy(last, buf); parse_base(buf, want); have = 1; memset(bad, 0, sizeof bad); }
    }
    if (g_awake == 2 && now - g_awake_at >= 6000000) { // the game normally asks which figures are there; if it doesn't, tell it
        int k = 0;
        lk(&g_lock);
        if (g_awake == 2) { for (int i = 0; i < NT; i++) if (g_fig[i].on) { fig_event(i, 0); k++; } g_awake = 3; }
        ulk(&g_lock);
        logw("connected, the game didn't ask: told it about %d figures", k);
    }
    if (!have) return;
    for (int i = 0; i < NT; i++) {
        Fig *t = &g_fig[i];
        if (t->on && (!want[i].on || strcmp(t->file, want[i].file) != 0)) {      // take it off
            save_fig(i);
            if (t->dirty) continue;
            lk(&g_lock);
            if (g_awake == 3) fig_event(i, 1);
            t->on = 0;
            ulk(&g_lock);
            g_off_at[i] = now;
            g_lchange++;
            logw("off: %d %s", i + 1, t->name);
        }
        if (!t->on && want[i].on && !bad[i] && (!g_off_at[i] || now - g_off_at[i] >= OFF_US)) {   // put it on
            uint8_t img[TAG + 1];
            char path[128];
            snprintf(path, sizeof path, DIR "figures/%s", want[i].file);
            if (get_file(path, img, sizeof img) != TAG) { bad[i] = 1; logw("no figure %s", want[i].file); continue; }
            lk(&g_lock);
            memcpy(t->img, img, TAG);
            t->dirty = t->writes = 0;
            strcpy(t->file, want[i].file);
            strcpy(t->name, want[i].name);
            t->on = 1;
            if (g_awake == 3) fig_event(i, 0);
            ulk(&g_lock);
            g_lchange++;
            logw("on: %d %s", i + 1, t->name);
        }
    }
    for (int i = 0; i < NT; i++) if (g_fig[i].dirty) save_fig(i);
}
static void state_step(uint64_t now) {               // lights and figures for the app
    static int seen = -1, opens = -1;
    static uint64_t at;
    if ((g_lchange == seen && g_opens == opens && now - at < 5000000) || now - at < 100000) return;
    seen = g_lchange; opens = g_opens; at = now;
    char s[1800];
    int n = snprintf(s, sizeof s, "ver=0.04\nopen=%d\nawake=%d\ncmds=%d\n", g_opens, g_awake, g_cmds);
    for (int i = 0; i < 3; i++) {
        Light l = g_light[i];
        n += snprintf(s + n, sizeof s - n, "light%d=%d,%d,%d,%d,%d,%d,%d\n", i + 1, l.mode, l.r, l.g, l.b, l.a[0], l.a[1], l.a[2]);
    }
    for (int i = 0; i < NT; i++) if (g_fig[i].on) n += snprintf(s + n, sizeof s - n, "fig%d=%s|%d\n", i + 1, g_fig[i].file, g_fig[i].writes);
    n += snprintf(s + n, sizeof s - n, "end\n");
    put_file(DIR "state.txt", s, n, 0);
}

// ---------- pretend USB device ----------
static volatile int g_fake;
static uint64_t g_fdev[32], g_fhnd[32];
static libusb_device *g_flist[2];
#define NX 128
static struct libusb_transfer g_ft[NX];              // the game takes one for every report and gives it back in its callback
static volatile char g_ftu[NX];
static int g_ftn;
static struct libusb_transfer *g_sent[64];           // messages the game still has to hear "sent" about (under g_lock)
static int g_sh, g_st;
static struct libusb_transfer *g_in[64];             // reads the game is waiting for (under g_lock)
static int g_inh, g_int;
struct libusb_endpoint_descriptor {                  // (the SDK header only names it) 0x20 bytes
    uint8_t bLength, bDescriptorType, bEndpointAddress, bmAttributes;
    uint16_t wMaxPacketSize;
    uint8_t bInterval, bRefresh, bSynchAddress;
    const unsigned char *extra;
    int32_t extra_length;
};
static struct libusb_endpoint_descriptor g_fep[2];
static struct libusb_interface_descriptor g_fif;
static struct libusb_interface g_fifs;
static struct libusb_config_descriptor g_fcfg;
static void fake_init(void) {
    g_fep[0].bLength = 7; g_fep[0].bDescriptorType = 5; g_fep[0].bEndpointAddress = 0x81; g_fep[0].bmAttributes = 3;
    g_fep[0].wMaxPacketSize = 32; g_fep[0].bInterval = 1;
    g_fep[1] = g_fep[0]; g_fep[1].bEndpointAddress = 0x01;
    g_fif.bLength = 9; g_fif.bDescriptorType = 4; g_fif.bNumEndpoints = 2; g_fif.bInterfaceClass = 3; g_fif.endpoint = g_fep;
    g_fifs.altsetting = &g_fif; g_fifs.num_altsetting = 1;
    g_fcfg.bLength = 9; g_fcfg.bDescriptorType = 2; g_fcfg.wTotalLength = 41; g_fcfg.bNumInterfaces = 1;
    g_fcfg.bConfigurationValue = 1; g_fcfg.bmAttributes = 0x80; g_fcfg.MaxPower = 250; g_fcfg.interface = &g_fifs;
}
static GAPI int32_t f_GetDeviceList(libusb_device ***list) {
    g_flist[0] = g_fake ? (libusb_device *)g_fdev : 0;
    if (list) *list = g_flist;
    return g_fake ? 1 : 0;
}
static GAPI void f_FreeDeviceList(libusb_device **list, int32_t unref) { (void)list; (void)unref; }
static GAPI int32_t f_GetDeviceDescriptor(libusb_device *dev, struct libusb_device_descriptor *d) {
    if (!d) return 0;
    memset(d, 0, sizeof *d);
    if (dev != (libusb_device *)g_fdev) return 0;    // a device from an older list: nothing the game wants
    d->bLength = 18; d->bDescriptorType = 1; d->bcdUSB = 0x0200; d->bMaxPacketSize0 = 32;
    d->idVendor = 0x0E6F; d->idProduct = 0x0129; d->bcdDevice = 0x0200;
    d->iManufacturer = 1; d->iProduct = 2; d->iSerialNumber = 3; d->bNumConfigurations = 1;
    return 0;
}
static GAPI uint8_t f_GetBusNumber(libusb_device *dev) { (void)dev; return 1; }
static GAPI uint8_t f_GetDeviceAddress(libusb_device *dev) { (void)dev; return 0x55; }
static GAPI void f_FreeTransfer(struct libusb_transfer *t);
static void drop_waiting(void) {                     // a new connection: nothing from the old one is called any more (under g_lock)
    for (; g_inh != g_int; g_inh = (g_inh + 1) % 64) f_FreeTransfer(g_in[g_inh]);
    for (; g_sh != g_st; g_sh = (g_sh + 1) % 64) f_FreeTransfer(g_sent[g_sh]);
    g_inh = g_int = g_sh = g_st = 0;
}
static GAPI libusb_device_handle *f_OpenDeviceWithVidPid(uint16_t v, uint16_t p) {
    if (!g_fake || v != 0x0E6F || p != 0x0129) return 0;
    lk(&g_lock);
    drop_waiting();
    g_qh = g_qt = 0;
    g_awake = 0;
    g_opens++;
    ulk(&g_lock);
    logw("pretend base: opened by the game (%d)", g_opens);
    return (libusb_device_handle *)g_fhnd;
}
static GAPI int32_t f_GetConfigDescriptor(libusb_device *dev, uint8_t i, struct libusb_config_descriptor **c) {
    (void)dev; (void)i;
    if (c) *c = &g_fcfg;
    return 0;
}
static GAPI void f_FreeConfigDescriptor(struct libusb_config_descriptor *c) { (void)c; }
static GAPI int32_t f_KernelDriverActive(libusb_device_handle *h, int32_t n) { (void)h; (void)n; return 1; }   // the game insists on 1
static GAPI int32_t f_ok(void) { return 0; }         // DetachKernelDriver, ClaimInterface, ResetDevice
static GAPI int32_t f_CheckConnected(libusb_device_handle *h) { (void)h; return g_fake ? 0 : -1; }
static GAPI int32_t f_GetMaxPacketSize(libusb_device *dev, uint8_t ep) { (void)dev; (void)ep; return 32; }
static GAPI struct libusb_transfer *f_AllocTransfer(int32_t iso) {
    (void)iso;
    unsigned k = 0;
    for (int i = 0; i < 2 * NX; i++) {               // the next free one; if none is free (a game that never gives them back) the oldest
        k = (unsigned)__atomic_fetch_add(&g_ftn, 1, __ATOMIC_SEQ_CST) % NX;
        if (!__atomic_test_and_set(&g_ftu[k], __ATOMIC_ACQUIRE)) break;
    }
    struct libusb_transfer *t = &g_ft[k];
    memset(t, 0, sizeof *t);
    return t;
}
static GAPI void f_FillInterruptTransfer(struct libusb_transfer *t, libusb_device_handle *h, unsigned char ep, unsigned char *buf,
                                         int32_t len, libusb_transfer_cb_fn cb, void *ud, uint32_t to) {
    if (!t) return;
    t->dev_handle = h; t->endpoint = ep; t->type = 3; t->timeout = to; t->buffer = buf; t->length = len;
    t->callback = cb; t->user_data = ud;
}
static GAPI int32_t f_SubmitTransfer(struct libusb_transfer *t) {
    if (!t) return -1;
    lk(&g_lock);
    if (t->endpoint & 0x80) {
        int n = (g_int + 1) % 64;
        if (n != g_inh) { g_in[g_int] = t; g_int = n; }
    } else if (t->buffer) {                          // a message: read right here; the game hears "sent" from the pump thread
        command(t->buffer, t->length);
        t->status = 0; t->actual_length = t->length;
        int n = (g_st + 1) % 64;
        if (t->callback && n != g_sh) { g_sent[g_st] = t; g_st = n; }
    }
    ulk(&g_lock);
    return 0;
}
static GAPI int32_t f_HandleEvents(void) { sceKernelUsleep(20000); return 0; }   // the pump thread does the work
static GAPI int32_t f_HandleEventsTimeout(int32_t *tv) { (void)tv; sceKernelUsleep(2000); return 0; }
// calls LEGO Dimensions didn't use; here in case this game does
static GAPI void f_Close(libusb_device_handle *h) { (void)h; lk(&g_lock); drop_waiting(); g_awake = 0; g_lchange++; ulk(&g_lock); logw("pretend base: closed by the game"); }
static GAPI int32_t f_Open(libusb_device *dev, libusb_device_handle **h) {
    if (!h || dev != (libusb_device *)g_fdev) return -4;                      // no such device
    *h = f_OpenDeviceWithVidPid(0x0E6F, 0x0129);
    return *h ? 0 : -4;
}
static GAPI libusb_device *f_GetDevice(libusb_device_handle *h) { (void)h; return (libusb_device *)g_fdev; }
static GAPI int32_t f_GetConfiguration(libusb_device_handle *h, int32_t *c) { (void)h; if (c) *c = 1; return 0; }
static GAPI int32_t f_GetActiveConfigDescriptor(libusb_device *dev, struct libusb_config_descriptor **c) { return f_GetConfigDescriptor(dev, 0, c); }
static GAPI void f_FreeTransfer(struct libusb_transfer *t) {
    if (t >= g_ft && t < g_ft + NX) __atomic_clear(&g_ftu[t - g_ft], __ATOMIC_RELEASE);
}
static GAPI int32_t f_CancelTransfer(struct libusb_transfer *t) {             // only a waiting read can be cancelled
    int found = 0;
    lk(&g_lock);
    int o = g_inh;
    for (int i = g_inh; i != g_int; i = (i + 1) % 64) {
        if (g_in[i] == t) { found = 1; continue; }
        g_in[o] = g_in[i];
        o = (o + 1) % 64;
    }
    g_int = o;
    ulk(&g_lock);
    if (found && t->callback) { t->status = 3; t->actual_length = 0; t->callback(t); }
    return found ? 0 : -5;
}
static GAPI int32_t f_InterruptTransfer(libusb_device_handle *h, unsigned char ep, unsigned char *data, int32_t len, int32_t *got, uint32_t ms) {
    (void)h;
    if (got) *got = 0;
    if (!g_fake) return -4;
    if (!(ep & 0x80)) { lk(&g_lock); command(data, len); ulk(&g_lock); if (got) *got = len; return 0; }
    uint64_t end = sceKernelGetProcessTime() + (uint64_t)ms * 1000;
    for (;;) {
        int ok = 0;
        lk(&g_lock);
        if (g_qh != g_qt) { memcpy(data, g_q[g_qh], len < 32 ? len : 32); g_qh = (g_qh + 1) % NQ; ok = 1; }
        ulk(&g_lock);
        if (ok) { if (got) *got = len < 32 ? len : 32; return 0; }
        if (!g_fake) return -4;
        if (ms && sceKernelGetProcessTime() >= end) return -7;                // timed out, like the real one
        sceKernelUsleep(1000);
    }
}
static GAPI int32_t f_ControlTransfer(libusb_device_handle *h, uint8_t rt, uint8_t rq, uint16_t v, uint16_t i, unsigned char *data, uint16_t len, uint32_t ms) {
    (void)h; (void)ms;
    logw("control %02x %02x %04x %04x len %d", rt, rq, v, i, len);
    if (rt & 0x80) { if (data) memset(data, 0, len); }
    return len;
}
// hands waiting reports to the game. 1 = did something
static int pump(void) {
    struct libusb_transfer *t = 0;
    lk(&g_lock);
    if (g_sh != g_st) {                              // "sent" first, like the real one
        t = g_sent[g_sh];
        g_sh = (g_sh + 1) % 64;
        ulk(&g_lock);
        t->callback(t);
        return 1;
    }
    if (g_fake && g_qh != g_qt && g_inh != g_int) {
        t = g_in[g_inh];
        g_inh = (g_inh + 1) % 64;
        memcpy(t->buffer, g_q[g_qh], 32);
        g_qh = (g_qh + 1) % NQ;
    }
    ulk(&g_lock);
    if (!t) return 0;
    t->status = 0;
    t->actual_length = t->length;
    t->callback(t);                                  // the game takes the report and asks for the next one in here
    return 1;
}

// ---------- pointing the game's jump entries at us ----------
typedef struct { const char *name; uint64_t plt, got; void *hook; } Fk;
#define GAME_KNOWN 1        // the addresses below are right for CUSA01705
#define NFAKE 18
static const Fk g_fk[NFAKE] = {                      // GetDeviceList last: nothing is found before everything is ours
    {"FreeDeviceList",         0x1f309a0, 0x25fa908, (void *)f_FreeDeviceList},
    {"GetDeviceDescriptor",    0x1f309d0, 0x25fa920, (void *)f_GetDeviceDescriptor},
    {"GetDeviceAddress",       0x1f309e0, 0x25fa928, (void *)f_GetDeviceAddress},
    {"Open",                   0x1f309f0, 0x25fa930, (void *)f_Open},
    {"GetConfiguration",       0x1f30a10, 0x25fa940, (void *)f_GetConfiguration},
    {"GetActiveConfigDescriptor",0x1f30a20, 0x25fa948, (void *)f_GetActiveConfigDescriptor},
    {"KernelDriverActive",     0x1f30a30, 0x25fa950, (void *)f_KernelDriverActive},
    {"DetachKernelDriver",     0x1f30a40, 0x25fa958, (void *)f_ok},
    {"Close",                  0x1f30a50, 0x25fa960, (void *)f_Close},
    {"SetConfiguration",       0x1f30a60, 0x25fa968, (void *)f_ok},
    {"ClaimInterface",         0x1f30a70, 0x25fa970, (void *)f_ok},
    {"CheckConnected",         0x1f30a80, 0x25fa978, (void *)f_CheckConnected},
    {"AllocTransfer",          0x1f30aa0, 0x25fa988, (void *)f_AllocTransfer},
    {"FillInterruptTransfer",  0x1f30ab0, 0x25fa990, (void *)f_FillInterruptTransfer},
    {"SubmitTransfer",         0x1f30ac0, 0x25fa998, (void *)f_SubmitTransfer},
    {"FreeTransfer",           0x1f30ad0, 0x25fa9a0, (void *)f_FreeTransfer},
    {"HandleEvents",           0x1f30ae0, 0x25fa9a8, (void *)f_HandleEvents},
    {"GetDeviceList",          0x1f309c0, 0x25fa918, (void *)f_GetDeviceList},
};
static uint8_t g_saved[NFAKE][16];
static int g_npatch;
static void write16(uint64_t at, const uint8_t *b) { // safe while other threads run: "jump to itself" first, the first 2 bytes last
    volatile uint16_t *head = (volatile uint16_t *)at;
    *head = 0xFEEB;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    memcpy((uint8_t *)at + 2, b + 2, 14);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *head = (uint16_t)(b[0] | b[1] << 8);
}
static int entries_ok(void) {                        // look only: are all exactly the jump entries we expect
    for (int i = 0; i < NFAKE; i++) {
        uint64_t at = g_base + g_fk[i].plt;
        const uint8_t *p = (const uint8_t *)at;
        if (!readable(at, 16) || p[0] != 0xFF || p[1] != 0x25 || p[6] != 0x68 || p[11] != 0xE9 ||
            at + 6 + *(const int32_t *)(p + 2) != g_base + g_fk[i].got) { logw("%s: not the entry we expect", g_fk[i].name); return 0; }
    }
    return 1;
}
static int entries_take(void) {
    uint64_t lo = ~0ull, hi = 0;
    for (int i = 0; i < NFAKE; i++) { uint64_t p = g_base + g_fk[i].plt; if (p < lo) lo = p; if (p + 16 > hi) hi = p + 16; }
    if (sceKernelMprotect((void *)lo, hi - lo, VM_PROT_ALL) != 0) { logw("can't change the jump entries"); return 0; }
    for (int i = 0; i < NFAKE; i++) {
        uint8_t b[16] = {0xFF, 0x25, 0, 0, 0, 0};    // jmp [rip+0] ; dq target ; nop nop
        uint64_t t = (uint64_t)g_fk[i].hook, at = g_base + g_fk[i].plt;
        memcpy(b + 6, &t, 8);
        b[14] = b[15] = 0x90;
        memcpy(g_saved[i], (const void *)at, 16);
        write16(at, b);
        g_npatch = i + 1;
    }
    return 1;
}
static void entries_back(void) { while (g_npatch > 0) { g_npatch--; write16(g_base + g_fk[g_npatch].plt, g_saved[g_npatch]); } }

// ---------- when to start ----------
// the game's USB driver object, 0 until its base code runs (scan thread, event thread and the base's own object are all made)
static uint64_t game_drv(void) {
    uint64_t pp = *(volatile uint64_t *)(g_base + 0x2668c30), m = *(volatile uint64_t *)(g_base + 0x2668148);
    if (!pp || !m || !readable(pp, 8) || !readable(m, 0x60)) return 0;
    uint64_t d = *(volatile uint64_t *)pp, c = *(volatile uint64_t *)(m + 0x58);
    if (!d || !c || !readable(d, 0x2b8) || !readable(c, 0x19c0)) return 0;
    if (*(volatile uint64_t *)d != g_base + 0x23d8760 || *(volatile uint64_t *)(c + 0x19b8) != d) return 0;
    if (*(volatile uint64_t *)(d + 0x10) != c || !*(volatile uint64_t *)(c + 0x19b0)) return 0;                  // its update thread isn't there yet
    return d;
}
static int game_ready(void) { return game_drv() != 0; }
static int real_pad(void) { uint64_t d = game_drv(); return d && *(volatile uint64_t *)(d + 0x20) != 0; }      // it already found a real base
// Safety net, start.txt: 0 fine, 1 the last start isn't proven yet, 2 a 60 s start isn't proven yet. Anything but 0 at load = wait 60 s this time,
// once that start went fine for 20 s the next one is short again (never off for good)
static int g_mark;
static void mark_write(int v) {
    char c = '0' + v;
    int fd = sceKernelOpen(DIR "start.txt", 0x0001 | 0x0200 | 0x0400, 0777);
    if (fd >= 0) { sceKernelWrite(fd, &c, 1); sceKernelFsync(fd); sceKernelClose(fd); }
    g_mark = v;
}
static int mark_start(void) {                        // at load: seconds to wait
    char c = '0';
    if (get_file(DIR "start.txt", &c, 1) != 1) c = '0';
    g_mark = c >= '0' && c <= '3' ? c - '0' : 0;
    return g_mark ? 60 : 2;
}
static void mark_trying(void) { mark_write(g_mark ? 2 : 1); }       // right before taking over
//TEST-END

static void *pump_thread(void *arg) {
    (void)arg;
    for (;;) {
        int n = 0;
        while (n < 8 && pump()) n++;
        sceKernelUsleep(n ? 1000 : 2000);
    }
    return 0;
}
static void *worker(void *arg) {
    (void)arg;
    int wait = mark_start();
    if (wait > 2) logw("the last start didn't finish: waiting 60 s this time");
    uint64_t since = 0;
    for (;;) {
        uint64_t now = sceKernelGetProcessTime();
        if (!game_ready()) since = 0;
        else if (!since) { since = now; logw("the game waits for a base"); }
        else if (now - since >= (uint64_t)wait * 1000000) break;
        log_flush();
        sceKernelUsleep(250000);
    }
    if (real_pad()) { logw("a real base is plugged in: staying off"); log_flush(); notify("Disney Infinity: Using your real base"); return 0; }
    if (!entries_ok()) { log_flush(); notify("Disney Infinity: Couldnt start, check the log"); return 0; }
    fake_init();
    logw("taking over");
    log_flush();
    mark_trying();
    if (!entries_take()) { mark_write(0); log_flush(); notify("Disney Infinity: Couldnt start, check the log"); return 0; }
    OrbisPthread th;
    int r = scePthreadCreate(&th, NULL, pump_thread, NULL, "infpad_pump");
    if (r != 0) { entries_back(); mark_write(0); logw("no pump thread (0x%x)", r); log_flush(); return 0; }
    uint64_t at = sceKernelGetProcessTime();
    base_step(at);                                    // figures that are already chosen are there from the start
    g_fake = 1;
    logw("pretend base plugged in");
    int said = 0;
    for (;;) {
        uint64_t now = sceKernelGetProcessTime();
        base_step(now);
        state_step(now);
        log_flush();
        if (!said && g_awake == 3) { said = 1; notify("Disney Infinity: Fake Base Connected"); }
        if (g_mark && now - at > 20000000ULL) { logw(g_mark == 2 ? "start went fine, the next one is short again" : "start went fine"); mark_write(0); }
        sceKernelUsleep(100000);
    }
    return 0;
}

s32 attr_public plugin_load(s32 argc, const char *argv[]) {   // only checks the game and starts the worker; touches nothing
    (void)argc; (void)argv;
    g_t0 = sceKernelGetProcessTime();
    sceKernelMkdir("/data/infpad", 0777);
    sceKernelMkdir("/data/infpad/figures", 0777);
    g_fd = sceKernelOpen(DIR "log.txt", 0x0001 | 0x0200 | 0x0400, 0777);   // a new log every start
    logw("=== infpad 0.04");
    struct proc_info pi;
    memset(&pi, 0, sizeof pi);
    int r = sys_sdk_proc_info(&pi);
    char ver[8] = {0};
    memcpy(ver, pi.version, 6);
    logw("proc_info ret=%d title=%.16s version=%s base=0x%lx", r, pi.titleid, ver, (unsigned long)pi.base_address);
    static const uint8_t SIG[24] = {0x3d, 0x6f, 0x0e, 0x00, 0x00, 0x0f, 0x85, 0x86, 0x00, 0x00, 0x00, 0x0f, 0xb7, 0x45, 0xc2, 0x0f, 0xb7, 0xc0, 0x3d, 0x29, 0x01, 0x00, 0x00, 0x0f};   // "is it 0E6F:0129"
    if (r != 0 || !GAME_KNOWN || strncmp(pi.titleid, "CUSA01705", 9) != 0 || !readable(pi.base_address + 0x4f75f, 24) ||
        memcmp((const void *)(pi.base_address + 0x4f75f), SIG, 24) != 0 || !readable(pi.base_address + 0x2668148, 8) || !readable(pi.base_address + 0x2668c30, 8)) {
        logw("not the Disney Infinity 3.0 this was made for: doing nothing");
        log_flush();
        return 0;
    }
    g_base = pi.base_address;
    OrbisPthread th;
    int t = scePthreadCreate(&th, NULL, worker, NULL, "infpad");
    logw("worker thread start ret=%d", t);
    if (t != 0) log_flush();
    return 0;
}
s32 attr_public plugin_unload(s32 argc, const char *argv[]) { (void)argc; (void)argv; g_fake = 0; entries_back(); logw("=== stop"); log_flush(); return 0; }
s32 attr_module_hidden module_start(s64 argc, const void *args) { return 0; }
s32 attr_module_hidden module_stop(s64 argc, const void *args) { return 0; }
