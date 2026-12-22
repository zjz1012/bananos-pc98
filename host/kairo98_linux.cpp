/*
 * kairo98 — BananaOS (RG DS / RG DS Plus, RK3568) host for the Kairo98 PC-98 core.
 *
 * Hardware contract (docs/EMULATORS.md): two 640x480 or 1024x768 DSI panels on /dev/dri/card0
 * (top = BANANA_TOP, default DSI-2), the bottom panel's touchscreen (sysfs path contains
 * BANANA_TOUCH, default fe5e0000.i2c), the single rocknix-singleadc-joypad evdev device
 * (read, never grabbed), and ALSA "default" at 44.1 kHz S16 stereo.
 *
 * Screen use:
 *   top panel     PC-98 picture (640x400), aspect-fitted
 *   bottom panel  virtual PC-98 keyboard (3 pages) + touchpad + mouse buttons
 *
 * Hotkeys (pad, following BananaOS's convention):
 *   F + Start    quit (saves are written by core close)
 *   F + R / L    save / load state (slot, F+D-pad up/down changes slot)
 *   F + Select   screenshot (BMP in /data/screenshots)
 *   F + B        show / hide the bottom keyboard
 *   F + Y        FPS counter
 *   F + R2       hold to fast-forward
 *
 * Normal pad: A=Z B=X X=C Y=Space Start=Enter Select=Esc, D-pad=arrows, L/R=mouse buttons,
 *             L2=Shift R2=Ctrl, left stick moves the mouse.
 */

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <signal.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>

#include "alsa_min.h"
#include "kairo/machine_core.h"
#include "spleen_ascii_8x16.h"

// np2's composed picture straight from the core (RGB565, rows of 640 pixels). Reading it here
// skips MachineCore::frame()'s RGBA conversion, which the host would only convert again.
extern "C" {
const uint16_t *kairo98_frame_pixels(void);
void kairo98_frame_size(int *width, int *height);
// Where the core's time goes inside run_frame(): guest CPU, np2 events (GDC/vsync, timers,
// host glue) and ymfm synthesis, in nanoseconds. Draw is the np2 screen composition (unused).
void kairo98_machine_stage_times(unsigned long long *cpu_ns, unsigned long long *event_ns,
                                 unsigned long long *draw_ns, unsigned long long *fm_ns);
// Guest CPU counters: clock slices and instructions issued, plus the HLT/irq tallies.
void kairo98_machine_counters(unsigned long long *slices, unsigned long long *insts,
                              unsigned long long *sti, unsigned long long *skips);
// Runtime CPU speed (np2's multiple): the host lowers it when a frame overruns its budget.
int kairo98_machine_multiple(void);
void kairo98_machine_set_multiple(int multiple);
}

#ifndef KAIRO98_FONT_PATH
#define KAIRO98_FONT_PATH "assets/kairo98-font.bmp"
#endif

namespace fs = std::filesystem;

namespace {

constexpr double kCanvasW = 640.0;
constexpr double kCanvasH = 480.0;

volatile sig_atomic_t g_quit = 0;

void on_signal(int sig)
{
    (void)sig;
    g_quit = 1;
}

double now_sec()
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

// A small sysfs/procfs value as text, trailing whitespace trimmed; empty when unreadable.
std::string read_small_file(const char *path)
{
    FILE *f = std::fopen(path, "r");
    if (!f) return {};
    char buf[128] = {0};
    const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    size_t end = n;
    while (end && (buf[end - 1] == '\n' || buf[end - 1] == '\r' || buf[end - 1] == ' ')) --end;
    return std::string(buf, end);
}

// ---------------------------------------------------------------- logging

struct Logger {
    FILE *file = nullptr;
    bool verbose = false;

    void open(const std::string &path)
    {
        if (path.empty()) return;
        fs::path p(path);
        std::error_code ec;
        fs::create_directories(p.parent_path(), ec);
        file = std::fopen(path.c_str(), "a");
    }

    void line(const char *fmt, ...)
    {
        char buf[1024];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        std::fprintf(stderr, "%s\n", buf);
        if (file) {
            std::fprintf(file, "%s\n", buf);
            std::fflush(file);
        }
    }
};

Logger g_log;

// ---------------------------------------------------------------- DRM/KMS

struct KmsPanel {
    uint32_t conn = 0, crtc = 0, w = 0, h = 0;
    drm_mode_modeinfo mode{};
    uint32_t orig_fb = 0;
    uint32_t plane = 0, prop_fb = 0; // primary plane + its FB_ID property (atomic path)
    struct Buf {
        uint32_t handle = 0, fb = 0, pitch = 0;
        uint64_t size = 0;
        uint8_t *map = nullptr;
    } buf[3]; // triple-buffered: one on screen, one flip pending, one being drawn
    int front = 0;
    std::string name;
};

class KmsDisplay {
public:
    ~KmsDisplay() { close(); }

    bool open(std::string &err)
    {
        fd_ = ::open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
        if (fd_ < 0) {
            err = std::string("open /dev/dri/card0: ") + std::strerror(errno);
            return false;
        }
        bool got = false;
        for (int i = 0; i < 100; ++i) {
            if (::ioctl(fd_, DRM_IOCTL_SET_MASTER, 0) == 0) { got = true; break; }
            if (errno == EINVAL) { got = true; break; } // already master
            if (errno != EBUSY && errno != EACCES) break;
            ::usleep(20000);
        }
        if (!got) {
            err = std::string("DRM SET_MASTER: ") + std::strerror(errno);
            ::close(fd_);
            fd_ = -1;
            return false;
        }
        master_ = true;

        drm_mode_card_res res{};
        if (drm_ioctl(DRM_IOCTL_MODE_GETRESOURCES, &res)) { err = "DRM GETRESOURCES"; goto fail; }
        {
            uint32_t conns[16];
            if (res.count_connectors > 16) res.count_connectors = 16;
            res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
            res.count_fbs = res.count_crtcs = res.count_encoders = 0;
            if (drm_ioctl(DRM_IOCTL_MODE_GETRESOURCES, &res)) { err = "DRM GETRESOURCES(2)"; goto fail; }
            if (res.count_connectors > 16) res.count_connectors = 16;

            struct Found { KmsPanel p; };
            std::vector<KmsPanel> found, dsi;
            for (uint32_t i = 0; i < res.count_connectors; ++i) {
                drm_mode_get_connector c{};
                c.connector_id = conns[i];
                if (drm_ioctl(DRM_IOCTL_MODE_GETCONNECTOR, &c)) continue;
                if (c.connection != 1 || !c.encoder_id) continue;
                drm_mode_get_encoder e{};
                e.encoder_id = c.encoder_id;
                if (drm_ioctl(DRM_IOCTL_MODE_GETENCODER, &e) || !e.crtc_id) continue;
                drm_mode_crtc cr{};
                cr.crtc_id = e.crtc_id;
                if (drm_ioctl(DRM_IOCTL_MODE_GETCRTC, &cr) || !cr.mode_valid) continue;
                KmsPanel p;
                p.conn = conns[i];
                p.crtc = e.crtc_id;
                p.mode = cr.mode;
                p.w = cr.mode.hdisplay;
                p.h = cr.mode.vdisplay;
                p.orig_fb = cr.fb_id;
                const char *tn = c.connector_type == DRM_MODE_CONNECTOR_DSI ? "DSI"
                               : c.connector_type == DRM_MODE_CONNECTOR_HDMIA ? "HDMI-A"
                               : c.connector_type == DRM_MODE_CONNECTOR_eDP ? "eDP"
                               : c.connector_type == DRM_MODE_CONNECTOR_VIRTUAL ? "Virtual" : "Conn";
                char nm[32];
                std::snprintf(nm, sizeof(nm), "%s-%u", tn, c.connector_type_id);
                p.name = nm;
                found.push_back(p);
                if (c.connector_type == DRM_MODE_CONNECTOR_DSI) dsi.push_back(p);
            }
            if (dsi.size() == 2) found = dsi;
            if (found.size() != 2) {
                err = "need two connected panels, found " + std::to_string(found.size());
                goto fail;
            }
            const char *want = std::getenv("BANANA_TOP");
            if (!want || !*want) want = "DSI-2";
            int top = -1;
            for (int i = 0; i < 2; ++i)
                if (found[i].name == want) top = i;
            if (top < 0) {
                g_log.line("kairo98: top panel '%s' not found (have %s, %s); using first",
                           want, found[0].name.c_str(), found[1].name.c_str());
                top = 0;
            }
            p_[0] = found[top];
            p_[1] = found[top == 0 ? 1 : 0];
        }
        for (int s = 0; s < 2; ++s) {
            KmsPanel &p = p_[s];
            for (int k = 0; k < 3; ++k) {
                drm_mode_create_dumb cd{};
                cd.width = p.w;
                cd.height = p.h;
                cd.bpp = 32;
                if (drm_ioctl(DRM_IOCTL_MODE_CREATE_DUMB, &cd)) { err = "CREATE_DUMB"; goto fail; }
                p.buf[k].handle = cd.handle;
                p.buf[k].pitch = cd.pitch;
                p.buf[k].size = cd.size;
                drm_mode_fb_cmd fb{};
                fb.width = p.w;
                fb.height = p.h;
                fb.pitch = cd.pitch;
                fb.bpp = 32;
                fb.depth = 24;
                fb.handle = cd.handle;
                if (drm_ioctl(DRM_IOCTL_MODE_ADDFB, &fb)) { err = "ADDFB"; goto fail; }
                p.buf[k].fb = fb.fb_id;
                drm_mode_map_dumb md{};
                md.handle = cd.handle;
                if (drm_ioctl(DRM_IOCTL_MODE_MAP_DUMB, &md)) { err = "MAP_DUMB"; goto fail; }
                void *m = ::mmap(nullptr, cd.size, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, md.offset);
                if (m == MAP_FAILED) { err = "mmap dumb buffer"; goto fail; }
                p.buf[k].map = static_cast<uint8_t *>(m);
                std::memset(p.buf[k].map, 0, cd.size);
            }
            drm_mode_crtc sc{};
            sc.crtc_id = p.crtc;
            sc.fb_id = p.buf[0].fb;
            uint32_t conn = p.conn;
            sc.set_connectors_ptr = (uint64_t)(uintptr_t)&conn;
            sc.count_connectors = 1;
            sc.mode = p.mode;
            sc.mode_valid = 1;
            if (drm_ioctl(DRM_IOCTL_MODE_SETCRTC, &sc)) { err = "SETCRTC: " + std::string(std::strerror(errno)); goto fail; }
            p.front = 0;
        }
        atomic_ = init_atomic();
        g_log.line("kairo98: panels %s %ux%u (plane %u), %s %ux%u (plane %u); flips via %s",
                   p_[0].name.c_str(), p_[0].w, p_[0].h, p_[0].plane,
                   p_[1].name.c_str(), p_[1].w, p_[1].h, p_[1].plane,
                   atomic_ ? "atomic" : "legacy page-flip");
        return true;

    fail:
        ::close(fd_);
        fd_ = -1;
        master_ = false;
        return false;
    }

    void close()
    {
        if (fd_ < 0) return;
        wait_flips(120);
        for (int s = 0; s < 2; ++s) {
            KmsPanel &p = p_[s];
            if (p.orig_fb) {
                drm_mode_crtc sc{};
                sc.crtc_id = p.crtc;
                sc.fb_id = p.orig_fb;
                uint32_t conn = p.conn;
                sc.set_connectors_ptr = (uint64_t)(uintptr_t)&conn;
                sc.count_connectors = 1;
                sc.mode = p.mode;
                sc.mode_valid = 1;
                drm_ioctl(DRM_IOCTL_MODE_SETCRTC, &sc);
            }
        }
        if (master_) {
            ::ioctl(fd_, DRM_IOCTL_DROP_MASTER, 0);
            master_ = false;
        }
        for (int s = 0; s < 2; ++s) {
            KmsPanel &p = p_[s];
            for (int k = 0; k < 3; ++k) {
                if (p.buf[k].map) ::munmap(p.buf[k].map, p.buf[k].size);
                if (p.buf[k].fb) { uint32_t id = p.buf[k].fb; drm_ioctl(DRM_IOCTL_MODE_RMFB, &id); }
                if (p.buf[k].handle) {
                    drm_mode_destroy_dumb dd{};
                    dd.handle = p.buf[k].handle;
                    drm_ioctl(DRM_IOCTL_MODE_DESTROY_DUMB, &dd);
                }
                p.buf[k] = {};
            }
        }
        ::close(fd_);
        fd_ = -1;
    }

    int width(int s) const { return (int)p_[s].w; }
    int height(int s) const { return (int)p_[s].h; }
    int back_index(int s) const { return (p_[s].front + 1) % 3; }

    // the hidden scanout buffer of panel s: draw here, then call present()
    uint32_t *back(int s)
    {
        const int b = (p_[s].front + 1) % 3;
        return reinterpret_cast<uint32_t *>(p_[s].buf[b].map);
    }

    // the currently shown buffer (for screenshots)
    const uint32_t *front_pixels(int s) const
    {
        return reinterpret_cast<const uint32_t *>(p_[s].buf[p_[s].front].map);
    }

    void wait_flips(int timeout_ms)
    {
        if (pending_ <= 0) return;
        const int64_t end = (int64_t)(now_sec() * 1000.0) + timeout_ms;
        alignas(8) char ev[1024];
        while (pending_ > 0) {
            int64_t left = end - (int64_t)(now_sec() * 1000.0);
            if (left <= 0) break;
            struct pollfd pf;
            pf.fd = fd_;
            pf.events = POLLIN;
            pf.revents = 0;
            int r = ::poll(&pf, 1, (int)left);
            if (r <= 0) break;
            ssize_t n = ::read(fd_, ev, sizeof(ev));
            if (n <= 0) break;
            ssize_t off = 0;
            while (off + (ssize_t)sizeof(struct drm_event) <= n) {
                struct drm_event *e = reinterpret_cast<struct drm_event *>(ev + off);
                if (e->type == DRM_EVENT_FLIP_COMPLETE && pending_ > 0) --pending_;
                if (e->length == 0) break;
                off += e->length;
            }
        }
        // A flip that never came (asleep, lost master): never hang on it.
        if (pending_ > 0) pending_ = 0;
    }

    // Submit the next frame. With three buffers the picture being drawn never overlaps a
    // buffer that is still on screen or still flipping: the previous flip's completion is
    // waited for here, after drawing, so its vblank latency overlaps the frame's own work
    // instead of stalling the start of the next one.
    // Both panels' primary planes go in one atomic commit when the kernel supports it (one
    // FLIP_COMPLETE event per crtc); otherwise legacy page flip / SETCRTC per crtc.
    void present()
    {
        wait_flips(100);
        if (atomic_ && atomic_flip()) return;
        legacy_present();
    }

private:
    struct ObjProp {
        uint32_t id = 0;
        uint64_t value = 0;
        std::string name;
    };

    bool get_props(uint32_t obj_id, uint32_t obj_type, std::vector<ObjProp> &out)
    {
        drm_mode_obj_get_properties op{};
        op.obj_id = obj_id;
        op.obj_type = obj_type;
        if (drm_ioctl(DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &op)) return false;
        std::vector<uint32_t> ids(op.count_props);
        std::vector<uint64_t> vals(op.count_props); // the kernel writes __u64 prop values
        if (op.count_props) {
            op.props_ptr = (uint64_t)(uintptr_t)ids.data();
            op.prop_values_ptr = (uint64_t)(uintptr_t)vals.data();
            if (drm_ioctl(DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &op)) return false;
        }
        out.clear();
        for (uint32_t i = 0; i < op.count_props; ++i) {
            drm_mode_get_property g{};
            g.prop_id = ids[i];
            if (drm_ioctl(DRM_IOCTL_MODE_GETPROPERTY, &g)) continue;
            ObjProp e;
            e.id = ids[i];
            e.value = vals[i];
            e.name.assign(g.name, ::strnlen(g.name, DRM_PROP_NAME_LEN));
            out.push_back(e);
        }
        return true;
    }

    struct PlaneInfo {
        uint32_t id = 0, possible = 0;
        uint64_t type = ~0ull, crtc_val = 0, fb_val = 0;
        uint32_t prop_fb = 0;
        bool has_type = false;
    };

    bool plane_info(uint32_t id, PlaneInfo &pi)
    {
        pi = PlaneInfo{};
        pi.id = id;
        drm_mode_get_plane gp{};
        gp.plane_id = id;
        if (drm_ioctl(DRM_IOCTL_MODE_GETPLANE, &gp)) return false;
        pi.possible = gp.possible_crtcs;
        std::vector<ObjProp> props;
        if (!get_props(id, DRM_MODE_OBJECT_PLANE, props)) return true; // id/possible still valid
        for (const ObjProp &e : props) {
            if (e.name == "type") { pi.type = e.value; pi.has_type = true; }
            else if (e.name == "CRTC_ID") pi.crtc_val = e.value;
            else if (e.name == "FB_ID") { pi.fb_val = e.value; pi.prop_fb = e.id; }
        }
        return true;
    }

    bool init_atomic()
    {
        drm_mode_get_plane_res pr{};
        if (drm_ioctl(DRM_IOCTL_MODE_GETPLANERESOURCES, &pr)) return false;
        const uint32_t np = std::min<uint32_t>(pr.count_planes, 64);
        if (!np) return false;
        uint32_t planes[64] = {0};
        pr.count_planes = np;
        pr.plane_id_ptr = (uint64_t)(uintptr_t)planes;
        if (drm_ioctl(DRM_IOCTL_MODE_GETPLANERESOURCES, &pr)) return false;

        // possible_crtcs is a bitmask over the crtc ids GETRESOURCES lists.
        uint32_t crtc_ids[32] = {0};
        uint32_t nc = 0;
        {
            drm_mode_card_res res{};
            if (drm_ioctl(DRM_IOCTL_MODE_GETRESOURCES, &res)) return false;
            nc = std::min<uint32_t>(res.count_crtcs, 32);
            if (nc) {
                res.count_crtcs = nc;
                res.crtc_id_ptr = (uint64_t)(uintptr_t)crtc_ids;
                if (drm_ioctl(DRM_IOCTL_MODE_GETRESOURCES, &res)) nc = 0;
            }
        }

        // GETPLANE's own crtc_id field came back 0 for every plane on this kernel, so the
        // binding is read from the atomic properties instead: CRTC_ID / FB_ID / type.
        std::vector<PlaneInfo> infos;
        std::string table;
        for (uint32_t i = 0; i < np; ++i) {
            PlaneInfo pi;
            if (!plane_info(planes[i], pi)) continue;
            infos.push_back(pi);
            char buf[128];
            std::snprintf(buf, sizeof(buf), " %u:type=%s crtc=%llu fb=%llu poss=0x%x", pi.id,
                          pi.has_type ? std::to_string((unsigned long long)pi.type).c_str() : "?",
                          (unsigned long long)pi.crtc_val, (unsigned long long)pi.fb_val, pi.possible);
            table += buf;
        }
        g_log.line("kairo98: planes:%s", table.c_str());

        // For each panel pick the primary plane (type 1) that scans it out: the one whose
        // CRTC_ID / FB_ID properties name the crtc / framebuffer SETCRTC just put there,
        // with possible_crtcs covering the crtc as a tie-breaker.
        std::vector<bool> used(infos.size(), false);
        for (int s = 0; s < 2; ++s) {
            KmsPanel &p = p_[s];
            int crtc_bit = -1;
            for (uint32_t k = 0; k < nc; ++k)
                if (crtc_ids[k] == p.crtc) crtc_bit = (int)k;
            int best = -1, best_score = -1;
            for (size_t i = 0; i < infos.size(); ++i) {
                const PlaneInfo &pi = infos[i];
                if (used[i]) continue;
                if (pi.has_type && pi.type != 1) continue; // DRM_PLANE_TYPE_PRIMARY
                if (!pi.prop_fb) continue;
                int score = 0;
                if (pi.crtc_val == p.crtc) score += 4;
                if (pi.fb_val && pi.fb_val == p.buf[0].fb) score += 2;
                if (crtc_bit >= 0 && (pi.possible & (1u << crtc_bit))) score += 1;
                if (score > best_score) { best_score = score; best = (int)i; }
            }
            if (best < 0 || best_score == 0) {
                // No positive match: only take an unmatched primary if it is the only one left.
                int primaries_left = 0;
                for (size_t i = 0; i < infos.size(); ++i)
                    if (!used[i] && infos[i].prop_fb && (!infos[i].has_type || infos[i].type == 1))
                        ++primaries_left;
                if (best < 0 || primaries_left > 1) {
                    g_log.line("kairo98: %s: no primary plane for crtc %u", p.name.c_str(), p.crtc);
                    return false;
                }
            }
            used[best] = true;
            p.plane = infos[best].id;
            p.prop_fb = infos[best].prop_fb;
            g_log.line("kairo98: %s: crtc %u -> primary plane %u (score %d)", p.name.c_str(), p.crtc,
                       p.plane, best_score);
        }
        return true;
    }

    bool atomic_flip()
    {
        const int b0 = (p_[0].front + 1) % 3, b1 = (p_[1].front + 1) % 3;
        uint32_t objs[2] = {p_[0].plane, p_[1].plane};
        uint32_t cnts[2] = {1, 1};
        uint32_t props[2] = {p_[0].prop_fb, p_[1].prop_fb};
        uint64_t vals[2] = {p_[0].buf[b0].fb, p_[1].buf[b1].fb};
        drm_mode_atomic at{};
        at.flags = DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT;
        at.count_objs = 2;
        at.objs_ptr = (uint64_t)(uintptr_t)objs;
        at.count_props_ptr = (uint64_t)(uintptr_t)cnts;
        at.props_ptr = (uint64_t)(uintptr_t)props;
        at.prop_values_ptr = (uint64_t)(uintptr_t)vals;
        at.user_data = ++flip_seq_;
        const int r = drm_ioctl(DRM_IOCTL_MODE_ATOMIC, &at);
        if (r == 0) {
            pending_ += 2; // one FLIP_COMPLETE event per crtc in the commit
            p_[0].front = b0;
            p_[1].front = b1;
            return true;
        }
        if (!atomic_fail_logged_) {
            atomic_fail_logged_ = true;
            g_log.line("kairo98: atomic flip: %s; falling back to legacy page flip", std::strerror(errno));
        }
        return false;
    }

    void legacy_present()
    {
        for (int s = 0; s < 2; ++s) {
            KmsPanel &p = p_[s];
            const int b = (p.front + 1) % 3;
            drm_mode_crtc_page_flip pf{};
            pf.crtc_id = p.crtc;
            pf.fb_id = p.buf[b].fb;
            pf.flags = DRM_MODE_PAGE_FLIP_EVENT;
            if (drm_ioctl(DRM_IOCTL_MODE_PAGE_FLIP, &pf) == 0) {
                ++pending_;
                p.front = b;
            } else {
                if (!flip_logged_) {
                    flip_logged_ = true;
                    g_log.line("kairo98: page flip on %s: %s; falling back to SETCRTC", p.name.c_str(),
                               std::strerror(errno));
                }
                drm_mode_crtc sc{};
                sc.crtc_id = p.crtc;
                sc.fb_id = p.buf[b].fb;
                uint32_t conn = p.conn;
                sc.set_connectors_ptr = (uint64_t)(uintptr_t)&conn;
                sc.count_connectors = 1;
                sc.mode = p.mode;
                sc.mode_valid = 1;
                if (drm_ioctl(DRM_IOCTL_MODE_SETCRTC, &sc) == 0) {
                    p.front = b;
                } else if (!setcrtc_logged_) {
                    setcrtc_logged_ = true;
                    g_log.line("kairo98: SETCRTC on %s: %s", p.name.c_str(), std::strerror(errno));
                }
            }
        }
    }

    // (wait_flips, drm_ioctl and the fields live below)
public:
private:
    int drm_ioctl(unsigned long req, void *arg)
    {
        int r;
        do {
            r = ::ioctl(fd_, req, arg);
        } while (r == -1 && (errno == EINTR || errno == EAGAIN));
        return r;
    }

    int fd_ = -1;
    bool master_ = false;
    bool atomic_ = false;
    bool atomic_fail_logged_ = false;
    bool flip_logged_ = false;
    bool setcrtc_logged_ = false;
    uint64_t flip_seq_ = 0;
    int pending_ = 0;
    KmsPanel p_[2];
};

// ---------------------------------------------------------------- ALSA output

class AlsaOut {
public:
    ~AlsaOut() { close(); }

    bool is_open() const { return pcm_ != nullptr; }

    // "default" is exclusive on these boards: -EBUSY means another process (an emulator the menu
    // just closed, a Still-running kairo98, a music app) still holds the card. Retry a few times
    // instead of running the whole session silent.
    bool open(std::string &err, int tries = 1, int gap_ms = 100)
    {
        int r = -EBUSY;
        for (int i = 0; i < tries; ++i) {
            pcm_ = nullptr;
            r = snd_pcm_open(&pcm_, "default", SND_PCM_STREAM_PLAYBACK, 0);
            if (r >= 0) break;
            if (r != -EBUSY && r != -EAGAIN) break;
            if (i + 1 < tries) ::usleep((useconds_t)gap_ms * 1000);
        }
        if (r < 0) {
            err = std::string("snd_pcm_open: ") + snd_strerror(r);
            if (r == -EBUSY) {
                // Say whether the card is actually streaming (someone playing) right now.
                for (const char *st : {"/proc/asound/card0/pcm0p/sub0/status",
                                       "/proc/asound/card1/pcm0p/sub0/status"}) {
                    if (FILE *f = std::fopen(st, "r")) {
                        char line[96] = {0};
                        if (std::fgets(line, sizeof(line), f)) {
                            std::string l(line);
                            while (!l.empty() && (l.back() == '\n' || l.back() == '\r')) l.pop_back();
                            if (!l.empty()) { err += " (" + l + ")"; break; }
                        }
                        std::fclose(f);
                    }
                }
            }
            pcm_ = nullptr;
            return false;
        }
        r = snd_pcm_set_params(pcm_, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, 44100, 1, 60000);
        if (r < 0) {
            err = std::string("snd_pcm_set_params: ") + snd_strerror(r);
            snd_pcm_close(pcm_);
            pcm_ = nullptr;
            return false;
        }
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (ring_.size() != kRingFrames * 2) ring_.assign(kRingFrames * 2, 0);
            r_ = w_ = count_ = 0;
            quit_ = false;
        }
        th_ = std::thread([this] { run(); });
        return true;
    }

    // Called from the frame loop: queues the samples and returns at once. The blocking
    // snd_pcm_writei() happens on the writer thread, so a full sound card buffer no longer
    // eats 2-5 ms out of the 17.7 ms one frame has.
    void write(const int16_t *data, size_t frames)
    {
        if (!pcm_) return;
        if (frames > kRingFrames) frames = kRingFrames;
        {
            std::lock_guard<std::mutex> lk(mu_);
            const size_t room = kRingFrames - count_;
            if (frames > room) {
                // The writer fell behind by the whole ring: keep the older queued sound (it
                // matches what is on screen) and drop the newest frames.
                dropped_ += frames - room;
                frames = room;
            }
            const size_t first = std::min(frames, kRingFrames - w_);
            std::memcpy(ring_.data() + w_ * 2, data, first * 2 * sizeof(int16_t));
            if (frames > first)
                std::memcpy(ring_.data(), data + first * 2, (frames - first) * 2 * sizeof(int16_t));
            w_ = (w_ + frames) % kRingFrames;
            count_ += frames;
        }
        cv_.notify_one();
    }

    uint64_t dropped() const { return dropped_; }

    void close()
    {
        if (!pcm_) return;
        {
            std::lock_guard<std::mutex> lk(mu_);
            quit_ = true;
        }
        cv_.notify_all();
        if (th_.joinable()) th_.join();
        snd_pcm_close(pcm_);
        pcm_ = nullptr;
    }

private:
    static constexpr size_t kRingFrames = 44100; // one second of stereo S16

    void run()
    {
        std::vector<int16_t> chunk;
        for (;;) {
            size_t n = 0;
            {
                std::unique_lock<std::mutex> lk(mu_);
                cv_.wait(lk, [this] { return quit_ || count_ > 0; });
                if (quit_) break;
                n = std::min<size_t>(count_, 4096);
                chunk.resize(n * 2);
                const size_t first = std::min(n, kRingFrames - r_);
                std::memcpy(chunk.data(), ring_.data() + r_ * 2, first * 2 * sizeof(int16_t));
                if (n > first)
                    std::memcpy(chunk.data() + first * 2, ring_.data(), (n - first) * 2 * sizeof(int16_t));
                r_ = (r_ + n) % kRingFrames;
                count_ -= n;
            }
            const int16_t *data = chunk.data();
            size_t frames = n;
            while (frames > 0) {
                snd_pcm_sframes_t w = snd_pcm_writei(pcm_, data, (snd_pcm_uframes_t)frames);
                if (w < 0) {
                    if (snd_pcm_recover(pcm_, (int)w, 1) < 0) break;
                    continue;
                }
                if (w == 0) break;
                data += (size_t)w * 2;
                frames -= (size_t)w;
            }
        }
    }

    snd_pcm_t *pcm_ = nullptr;
    std::thread th_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::vector<int16_t> ring_;
    size_t r_ = 0, w_ = 0, count_ = 0;
    bool quit_ = false;
    uint64_t dropped_ = 0;
};

// ---------------------------------------------------------------- drawing

struct Canvas {
    uint32_t *px = nullptr;
    int w = 0, h = 0;
    double s = 1.0; // physical pixels per logical (640x480) pixel
};

void fill_phys(Canvas &c, int x0, int y0, int x1, int y1, uint32_t color)
{
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > c.w) x1 = c.w;
    if (y1 > c.h) y1 = c.h;
    if (x1 <= x0 || y1 <= y0) return;
    for (int y = y0; y < y1; ++y) {
        uint32_t *row = c.px + (size_t)y * c.w + x0;
        for (int x = x0; x < x1; ++x) row[x - x0] = color;
    }
}

void fill_rect(Canvas &c, double lx, double ly, double lw, double lh, uint32_t color)
{
    fill_phys(c, (int)std::lround(lx * c.s), (int)std::lround(ly * c.s),
              (int)std::lround((lx + lw) * c.s), (int)std::lround((ly + lh) * c.s), color);
}

void stroke_rect(Canvas &c, double lx, double ly, double lw, double lh, double t, uint32_t color)
{
    fill_rect(c, lx, ly, lw, t, color);
    fill_rect(c, lx, ly + lh - t, lw, t, color);
    fill_rect(c, lx, ly, t, lh, color);
    fill_rect(c, lx + lw - t, ly, t, lh, color);
}

void draw_text(Canvas &c, double lx, double ly, const char *text, uint32_t color, double scale = 1.0)
{
    const double u = scale * c.s;
    const int base_x = (int)std::lround(lx * c.s);
    const int base_y = (int)std::lround(ly * c.s);
    int pen = base_x;
    for (const char *p = text; *p; ++p) {
        unsigned char ch = (unsigned char)*p;
        if (ch < 0x20 || ch > 0x7e) ch = '?';
        const unsigned char *glyph = spleen_ascii_8x16[ch - 0x20];
        for (int row = 0; row < 16; ++row) {
            const unsigned bits = glyph[row];
            if (!bits) continue;
            const int y0 = base_y + (int)std::lround(row * u);
            const int y1 = base_y + (int)std::lround((row + 1) * u);
            for (int col = 0; col < 8; ++col) {
                if (bits & (0x80 >> col)) {
                    const int x0 = pen + (int)std::lround(col * u);
                    const int x1 = pen + (int)std::lround((col + 1) * u);
                    fill_phys(c, x0, y0, x1, y1, color);
                }
            }
        }
        pen += (int)std::lround(8.0 * u);
    }
}

int text_width_logical(const char *text, double scale = 1.0)
{
    return (int)std::lround(std::strlen(text) * 8.0 * scale);
}

// np2's frame (RGB565, fh rows of 640 pixels), aspect-fitted into the canvas nearest-neighbour
// and written as XRGB8888. Each source row is converted and expanded to the panel width once,
// then copied (memcpy) to every destination row that shows it; only the picture area is
// touched: the bars stay black from open until a size change clears them.
void draw_frame_rgb565(Canvas &c, const uint16_t *pix, int fw, int fh)
{
    struct Fit { const uint32_t *px; int x0, y0, dw, dh; };
    static Fit fits[4] = {};
    Fit *fit = nullptr;
    for (Fit &f : fits) if (f.px == c.px) { fit = &f; break; }
    if (!fit) for (Fit &f : fits) if (!f.px) { fit = &f; break; }
    if (!fit) fit = &fits[0];

    if (!pix || fw <= 0 || fh <= 0 || fw > 640) {
        fill_phys(c, 0, 0, c.w, c.h, 0);
        *fit = Fit{c.px, 0, 0, c.w, c.h};
        return;
    }
    const double sc = std::min((double)c.w / fw, (double)c.h / fh);
    const int dw = std::max(1, (int)std::lround(fw * sc));
    const int dh = std::max(1, (int)std::lround(fh * sc));
    const int x0 = (c.w - dw) / 2;
    const int y0 = (c.h - dh) / 2;
    if (fit->px != c.px || fit->x0 != x0 || fit->y0 != y0 || fit->dw != dw || fit->dh != dh) {
        fill_phys(c, 0, 0, c.w, c.h, 0);
        *fit = Fit{c.px, x0, y0, dw, dh};
    }
    static std::vector<int> cols;
    static std::vector<uint32_t> conv, out;
    if ((int)cols.size() < dw) cols.resize(dw);
    for (int x = 0; x < dw; ++x) {
        int sx = (int)(((int64_t)x * fw) / dw);
        if (sx >= fw) sx = fw - 1;
        cols[x] = sx;
    }
    if ((int)conv.size() < fw) conv.resize(fw);
    if ((int)out.size() < dw) out.resize(dw);

    int y = 0;
    while (y < dh) {
        int sy = (int)(((int64_t)y * fh) / dh);
        if (sy >= fh) sy = fh - 1;
        int y_end = y + 1;
        while (y_end < dh && (int)(((int64_t)y_end * fh) / dh) == sy) ++y_end;
        const uint16_t *src = pix + (size_t)sy * 640;
        for (int x = 0; x < fw; ++x) {
            const uint32_t p = src[x];
            const uint32_t r = (p >> 11) & 0x1f, g = (p >> 5) & 0x3f, b = p & 0x1f;
            conv[x] = (((r << 3) | (r >> 2)) << 16) | (((g << 2) | (g >> 4)) << 8) | ((b << 3) | (b >> 2));
        }
        for (int x = 0; x < dw; ++x) out[x] = conv[cols[x]];
        for (int yy = y; yy < y_end; ++yy)
            std::memcpy(c.px + (size_t)(y0 + yy) * c.w + x0, out.data(), (size_t)dw * 4);
        y = y_end;
    }
}

// ---------------------------------------------------------------- keyboard pages

struct KeyDef {
    const char *label;
    unsigned char code;
    float width;
    bool chord;
};

struct KeyRect {
    double x = 0, y = 0, w = 0, h = 0;
    KeyDef def{};
};

struct Page {
    std::string name;
    std::vector<std::vector<KeyDef>> rows;
    std::vector<KeyRect> rects;
};

KeyDef K(const char *label, unsigned char code, float width = 1.0f, bool chord = false)
{
    return KeyDef{label, code, width, chord};
}

std::vector<Page> build_pages()
{
    std::vector<Page> pages;

    Page abc;
    abc.name = "ABC";
    abc.rows.push_back({K("Esc", 0x00, 1.3f), K("1", 0x01), K("2", 0x02), K("3", 0x03), K("4", 0x04),
                        K("5", 0x05), K("6", 0x06), K("7", 0x07), K("8", 0x08), K("9", 0x09), K("0", 0x0a),
                        K("-", 0x0b), K("^", 0x0c), K("\\", 0x0d), K("Back", 0x0e, 1.5f)});
    abc.rows.push_back({K("Tab", 0x0f, 1.3f), K("q", 0x10), K("w", 0x11), K("e", 0x12), K("r", 0x13),
                        K("t", 0x14), K("y", 0x15), K("u", 0x16), K("i", 0x17), K("o", 0x18), K("p", 0x19),
                        K("@", 0x1a), K("[", 0x1b), K("Enter", 0x1c, 1.5f)});
    abc.rows.push_back({K("Caps", 0x71, 1.4f), K("a", 0x1d), K("s", 0x1e), K("d", 0x1f), K("f", 0x20),
                        K("g", 0x21), K("h", 0x22), K("j", 0x23), K("k", 0x24), K("l", 0x25),
                        K(";", 0x26), K(":", 0x27), K("]", 0x28)});
    abc.rows.push_back({K("Shift", 0x70, 1.5f), K("z", 0x29), K("x", 0x2a), K("c", 0x2b), K("v", 0x2c),
                        K("b", 0x2d), K("n", 0x2e), K("m", 0x2f), K(",", 0x30), K(".", 0x31), K("/", 0x32),
                        K("_", 0x33, 1.0f, true), K("Shift", 0x7d, 1.5f)});
    abc.rows.push_back({K("Ctrl", 0x74), K("Graph", 0x73), K("Nfer", 0x51), K("Xfer", 0x35),
                        K("Space", 0x34, 4.0f), K("Kana", 0x72), K("Ins", 0x38), K("Del", 0x39)});
    pages.push_back(std::move(abc));

    Page sym;
    sym.name = "?123";
    sym.rows.push_back({K("1", 0x01), K("2", 0x02), K("3", 0x03), K("4", 0x04), K("5", 0x05), K("6", 0x06),
                        K("7", 0x07), K("8", 0x08), K("9", 0x09), K("0", 0x0a), K("Back", 0x0e, 1.5f)});
    sym.rows.push_back({K("!", 0x01, 1.0f, true), K("\"", 0x02, 1.0f, true), K("#", 0x03, 1.0f, true),
                        K("$", 0x04, 1.0f, true), K("%", 0x05, 1.0f, true), K("&", 0x06, 1.0f, true),
                        K("'", 0x07, 1.0f, true), K("(", 0x08, 1.0f, true), K(")", 0x09, 1.0f, true),
                        K("0", 0x0a, 1.0f, true)});
    sym.rows.push_back({K("-", 0x0b), K("^", 0x0c), K("\\", 0x0d), K("@", 0x1a), K("[", 0x1b), K("]", 0x28),
                        K(";", 0x26), K(":", 0x27), K(",", 0x30), K(".", 0x31), K("/", 0x32)});
    sym.rows.push_back({K("=", 0x0b, 1.0f, true), K("`", 0x0c, 1.0f, true), K("|", 0x0d, 1.0f, true),
                        K("~", 0x1a, 1.0f, true), K("{", 0x1b, 1.0f, true), K("}", 0x28, 1.0f, true),
                        K("+", 0x26, 1.0f, true), K("*", 0x27, 1.0f, true), K("<", 0x30, 1.0f, true),
                        K(">", 0x31, 1.0f, true), K("?", 0x32, 1.0f, true), K("_", 0x33, 1.0f, true)});
    sym.rows.push_back({K("Esc", 0x00, 1.3f), K("Tab", 0x0f), K("Ins", 0x38), K("Del", 0x39),
                        K("Space", 0x34, 4.0f), K("Enter", 0x1c, 1.5f)});
    pages.push_back(std::move(sym));

    Page pc;
    pc.name = "PC-98";
    pc.rows.push_back({K("Stop", 0x60, 1.4f), K("Copy", 0x61, 1.4f), K("F1", 0x62), K("F2", 0x63),
                       K("F3", 0x64), K("F4", 0x65), K("F5", 0x66), K("F6", 0x67), K("F7", 0x68),
                       K("F8", 0x69), K("F9", 0x6a), K("F10", 0x6b)});
    pc.rows.push_back({K("VF1", 0x52), K("VF2", 0x53), K("VF3", 0x54), K("VF4", 0x55), K("VF5", 0x56),
                       K("Home", 0x3e), K("Help", 0x3f), K("Roll^", 0x36), K("Rollv", 0x37),
                       K("Ins", 0x38), K("Del", 0x39)});
    pc.rows.push_back({K("7", 0x42), K("8", 0x43), K("9", 0x44), K("/", 0x41), K("*", 0x45), K("-", 0x40)});
    pc.rows.push_back({K("4", 0x46), K("5", 0x47), K("6", 0x48), K("+", 0x49), K("=", 0x4d), K("Up", 0x3a)});
    pc.rows.push_back({K("1", 0x4a), K("2", 0x4b), K("3", 0x4c), K("0", 0x4e), K(",", 0x4f), K(".", 0x50),
                       K("Left", 0x3b), K("Down", 0x3d), K("Right", 0x3c)});
    pages.push_back(std::move(pc));

    const double X0 = 4.0, Y0 = 26.0, W = 632.0, ROW_H = 50.0, GAP = 3.0;
    for (Page &pg : pages) {
        const int nrows = (int)pg.rows.size();
        for (int r = 0; r < nrows; ++r) {
            const auto &row = pg.rows[r];
            float units = 0;
            for (const KeyDef &k : row) units += k.width;
            const double avail = W - GAP * (double)((int)row.size() - 1);
            const double unit = avail / units;
            double x = X0;
            const double y = Y0 + r * (ROW_H + GAP);
            for (const KeyDef &k : row) {
                KeyRect kr;
                kr.x = x;
                kr.y = y;
                kr.w = unit * k.width;
                kr.h = ROW_H;
                kr.def = k;
                pg.rects.push_back(kr);
                x += kr.w + GAP;
            }
        }
    }
    return pages;
}

// bottom-area layout (logical 640x480)
constexpr double kPadX = 4, kPadY = 294, kPadW = 414, kPadH = 180;
constexpr double kMouseX = 422, kMouseW = 118, kMouseH = 86;
constexpr double kMouseLY = 294, kMouseRY = 388;
constexpr double kTabX = 544, kTabW = 92, kTabH = 58;
constexpr double kTabY[3] = {294, 354, 414};

inline bool in_rect(double x, double y, double rx, double ry, double rw, double rh)
{
    return x >= rx && x < rx + rw && y >= ry && y < ry + rh;
}

// ---------------------------------------------------------------- App

struct Options {
    std::string rom;
    std::string firmware, home, data_dir, font, states_root, log_path, screenshots;
    std::string floppy_b, cd;
    int base_clock = 25;
    int gdc_clock = 50;
    int cpu_multiple = 20;
    bool auto_clock = true;
    bool skip_mem_check = true;
    bool own_bios = false;
    bool headless = false;
    bool no_audio = false;
    int frames = 300;
};

std::string safe_name(const std::string &path)
{
    std::string base = fs::path(path).stem().string();
    std::string out;
    for (char c : base) {
        const unsigned char u = (unsigned char)c;
        if ((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') || c == '-' || c == '_')
            out.push_back(c);
        else
            out.push_back('_');
    }
    if (out.empty()) out = "game";
    return out;
}

class App {
public:
    App(Options &o, kairo::MachineCore *core) : o_(o), core_(core)
    {
        pages_ = build_pages();
        state_dir_ = o_.states_root + "/" + safe_name(o_.rom);
        fps_t0_ = now_sec();
        const char *tr = std::getenv("KAIRO98_TRACE");
        if (tr && *tr == '0') trace_ = false;
    }

    ~App()
    {
        for (int s = 0; s < 10; ++s) release_key(s);
        for (int s = 0; s < 10; ++s)
            if (slots_[s].mode == Slot::MouseBtn && slots_[s].mbtn) core_->mouse_button(slots_[s].mbtn, false);
    }

    bool quit = false;
    bool ui_visible = true;
    bool show_fps = false;
    bool fast_forward = false;
    double fps = 0.0;
    uint64_t frames = 0;
    std::string toast;
    double toast_until = 0.0;
    int state_slot = 1;

    void set_toast(const std::string &t) { toast = t; toast_until = now_sec() + 1.8; }

    // ---- touch ----
    void touch_down(int s, double lx, double ly)
    {
        Slot &sl = slots_[s];
        if (sl.mode == Slot::Key) release_key(s);
        sl = Slot{};
        sl.mode = Slot::None;
        sl.lx = sl.last_x = sl.start_x = lx;
        sl.ly = sl.last_y = sl.start_y = ly;
        sl.t0 = now_sec();
        if (!ui_visible) return;

        for (int i = 0; i < 3; ++i) {
            if (in_rect(lx, ly, kTabX, kTabY[i], kTabW, kTabH)) {
                if (page_ != i) { page_ = i; set_toast(pages_[page_].name); }
                sl.mode = Slot::Tab;
                return;
            }
        }
        const Page &pg = pages_[page_];
        for (size_t i = 0; i < pg.rects.size(); ++i) {
            const KeyRect &kr = pg.rects[i];
            if (in_rect(lx, ly, kr.x, kr.y, kr.w, kr.h)) {
                press_key(s, (int)i);
                sl.mode = Slot::Key;
                return;
            }
        }
        if (in_rect(lx, ly, kMouseX, kMouseLY, kMouseW, kMouseH)) {
            sl.mode = Slot::MouseBtn;
            sl.mbtn = 1;
            core_->mouse_button(1, true);
            return;
        }
        if (in_rect(lx, ly, kMouseX, kMouseRY, kMouseW, kMouseH)) {
            sl.mode = Slot::MouseBtn;
            sl.mbtn = 2;
            core_->mouse_button(2, true);
            return;
        }
        if (in_rect(lx, ly, kPadX, kPadY, kPadW, kPadH)) {
            sl.mode = Slot::Pad;
            return;
        }
    }

    void touch_move(int s, double lx, double ly)
    {
        Slot &sl = slots_[s];
        sl.lx = lx;
        sl.ly = ly;
        if (sl.mode == Slot::Key) {
            const Page &pg = pages_[sl.page];
            int hit = -1;
            for (size_t i = 0; i < pg.rects.size(); ++i) {
                const KeyRect &kr = pg.rects[i];
                if (in_rect(lx, ly, kr.x, kr.y, kr.w, kr.h)) { hit = (int)i; break; }
            }
            if (hit != sl.key) {
                release_key(s);
                if (hit >= 0) { press_key(s, hit); sl.mode = Slot::Key; }
                else sl.mode = Slot::None;
            }
        } else if (sl.mode == Slot::Pad) {
            const double dx = (lx - sl.last_x) * 1.0 + sl.fx;
            const double dy = (ly - sl.last_y) * 1.0 + sl.fy;
            const int ix = (int)dx, iy = (int)dy;
            sl.fx = dx - ix;
            sl.fy = dy - iy;
            if (ix || iy) core_->mouse_move(ix, iy);
            if (std::hypot(lx - sl.start_x, ly - sl.start_y) > 5.0) sl.moved = true;
        }
        sl.last_x = lx;
        sl.last_y = ly;
    }

    void touch_up(int s)
    {
        Slot &sl = slots_[s];
        if (sl.mode == Slot::Key) release_key(s);
        else if (sl.mode == Slot::Pad) {
            if (!sl.moved && now_sec() - sl.t0 < 0.30) {
                core_->mouse_button(1, true);
                core_->mouse_button(1, false);
            }
        } else if (sl.mode == Slot::MouseBtn && sl.mbtn) {
            core_->mouse_button(sl.mbtn, false);
        }
        sl = Slot{};
        sl.mode = Slot::None;
    }

    // ---- gamepad ----
    void pad_key(int code, bool down)
    {
        if (code == BTN_MODE) {
            f_down_ = down;
            if (!down) fast_forward = false;
            return;
        }
        if (code == BTN_TR2 && !down) fast_forward = false;
        if (down && f_down_) {
            switch (code) {
            case BTN_START: quit = true; break;
            case BTN_TR: save_state(); break;
            case BTN_TL: load_state(); break;
            case BTN_SELECT: screenshot(); break;
            case BTN_SOUTH: ui_visible = !ui_visible; set_toast(ui_visible ? "Keyboard on" : "Keyboard off"); break;
            case BTN_WEST: show_fps = !show_fps; break;
            case BTN_TR2: fast_forward = true; break;
            case BTN_DPAD_UP: state_slot = state_slot % 9 + 1; set_toast("Slot " + std::to_string(state_slot)); break;
            case BTN_DPAD_DOWN: state_slot = (state_slot + 7) % 9 + 1; set_toast("Slot " + std::to_string(state_slot)); break;
            default: break;
            }
            return;
        }
        switch (code) {
        case BTN_EAST: core_->key(0x29, down); break;   // A -> Z
        case BTN_SOUTH: core_->key(0x2a, down); break;  // B -> X
        case BTN_NORTH: core_->key(0x2b, down); break;  // X -> C
        case BTN_WEST: core_->key(0x34, down); break;   // Y -> Space
        case BTN_START: core_->key(0x1c, down); break;  // Enter
        case BTN_SELECT: core_->key(0x00, down); break; // Esc
        case BTN_DPAD_UP: core_->key(0x3a, down); break;
        case BTN_DPAD_DOWN: core_->key(0x3d, down); break;
        case BTN_DPAD_LEFT: core_->key(0x3b, down); break;
        case BTN_DPAD_RIGHT: core_->key(0x3c, down); break;
        case BTN_TL2: core_->key(0x70, down); break;    // Shift
        case BTN_TR2: core_->key(0x74, down); break;    // Ctrl
        case BTN_TL:
            core_->mouse_button(1, down);
            break;
        case BTN_TR:
            core_->mouse_button(2, down);
            break;
        default: break;
        }
    }

    // stick (called once per loop): mouse movement
    void apply_stick(double x_norm, double y_norm)
    {
        if (f_down_) return;
        const double dead = 0.12;
        if (std::fabs(x_norm) < dead) x_norm = 0;
        if (std::fabs(y_norm) < dead) y_norm = 0;
        stick_fx_ += x_norm * 5.0;
        stick_fy_ += y_norm * 5.0;
        const int ix = (int)stick_fx_, iy = (int)stick_fy_;
        stick_fx_ -= ix;
        stick_fy_ -= iy;
        if (ix || iy) core_->mouse_move(ix, iy);
    }

    // ---- state / screenshot ----
    void save_state()
    {
        const std::string dir = state_dir_ + "/slot" + std::to_string(state_slot);
        std::error_code ec;
        fs::create_directories(dir, ec);
        const int r = core_->save_state(dir);
        if (r != 0) g_log.line("kairo98: save_state(%s) = %d %s", dir.c_str(), r, core_->state_error().c_str());
        set_toast(r == 0 ? ("Saved slot " + std::to_string(state_slot)) : "Save failed");
    }

    void load_state()
    {
        const std::string dir = state_dir_ + "/slot" + std::to_string(state_slot);
        const int r = core_->load_state(dir);
        if (r != 0) g_log.line("kairo98: load_state(%s) = %d %s", dir.c_str(), r, core_->state_error().c_str());
        if (r == 0) set_toast("Loaded slot " + std::to_string(state_slot));
        else set_toast("Load failed");
    }

    bool latency_log_sec() const { return trace_; }

    void screenshot()
    {
        if (!disp_) return;
        std::string err;
        if (!write_bmp_top(*disp_, err)) { set_toast("Screenshot failed"); g_log.line("screenshot: %s", err.c_str()); }
        else set_toast("Screenshot saved");
    }

    void set_display(const KmsDisplay *d) { disp_ = d; }

    bool write_bmp_top(const KmsDisplay &disp, std::string &err);

    // ---- drawing ----
    // The top panel repeats the same picture while the game sits on a menu or a text box:
    // compare the 640-wide RGB565 frame with the one drawn last and skip both the scaling and
    // the 3 MB scanout write when it is unchanged and this buffer already holds it.
    void draw_top(Canvas &c, const uint16_t *pix, int fw, int fh, int buf_idx)
    {
        const bool valid = pix && fw > 0 && fh > 0 && fw <= 640;
        const size_t n = valid ? (size_t)fh * 640 : 0;
        const bool same = valid && top_w_ == fw && top_h_ == fh && top_prev_.size() == n &&
                          std::memcmp(top_prev_.data(), pix, n * sizeof(uint16_t)) == 0;
        if (!same) {
            if (valid) {
                top_prev_.resize(n);
                std::memcpy(top_prev_.data(), pix, n * sizeof(uint16_t));
            } else {
                top_prev_.clear();
            }
            top_w_ = fw;
            top_h_ = fh;
            ++top_gen_;
        }
        const int slot = buf_idx % 3;
        if (same && top_buf_gen_[slot] == top_gen_) return;
        draw_frame_rgb565(c, pix, fw, fh);
        top_buf_gen_[slot] = top_gen_;
    }

    // The bottom panel's UI changes rarely (a key pressed, the toast, the page): render it into
    // a cached canvas only when its signature changes, and copy it to a scanout buffer only if
    // that buffer does not already hold this very image.
    void draw_bottom(Canvas &c, int buf_idx)
    {
        uint64_t sig = 1469598103934665603ull;
        const auto mix = [&sig](uint64_t v) { sig ^= v; sig *= 1099511628211ull; };
        mix(ui_visible ? 0x11 : 0x22);
        mix((uint64_t)c.w * 1315423911u + (uint64_t)c.h);
        if (ui_visible) {
            mix((uint64_t)page_ + 1);
            if (show_fps) mix((uint64_t)(int)(fps * 10.0) + 0x1000);
            if (!toast.empty() && now_sec() < toast_until)
                for (unsigned char ch : toast) mix((uint64_t)ch + 0x2000);
            mix(any_mouse(1) ? 0x3001 : 0x3000);
            mix(any_mouse(2) ? 0x3003 : 0x3002);
            const Page &pg = pages_[page_];
            for (size_t i = 0; i < pg.rects.size(); ++i) {
                bool pressed = false;
                for (int s = 0; s < 10; ++s)
                    if (slots_[s].mode == Slot::Key && slots_[s].page == page_ && slots_[s].key == (int)i) {
                        pressed = true;
                        break;
                    }
                if (pressed) mix((uint64_t)i + 0x4000);
            }
        }
        if (sig != ui_sig_ || ui_w_ != c.w || ui_h_ != c.h) {
            ui_cache_.assign((size_t)c.w * c.h, 0);
            Canvas cv{ui_cache_.data(), c.w, c.h, c.s};
            render_bottom(cv);
            ui_sig_ = sig;
            ui_w_ = c.w;
            ui_h_ = c.h;
            ui_buf_sig_[0] = ui_buf_sig_[1] = ui_buf_sig_[2] = 0;
        }
        const int slot = buf_idx % 3;
        if (ui_buf_sig_[slot] != sig) {
            std::memcpy(c.px, ui_cache_.data(), (size_t)c.w * c.h * 4);
            ui_buf_sig_[slot] = sig;
        }
    }

    void render_bottom(Canvas &c)
    {
        fill_phys(c, 0, 0, c.w, c.h, 0x00101620);
        if (!ui_visible) {
            draw_text(c, 12, 10, "Keyboard off  (F + B)", 0x00687a90);
            return;
        }
        // header
        fill_rect(c, 0, 0, 640, 24, 0x001b2736);
        draw_text(c, 6, 4, "Kairo98", 0x00d6e0ee);
        draw_text(c, 78, 4, pages_[page_].name.c_str(), 0x0078e0b0);
        if (show_fps) {
            char b[48];
            std::snprintf(b, sizeof(b), "%.1f fps", fps);
            draw_text(c, 540, 4, b, 0x00e8c050);
        }
        if (!toast.empty() && now_sec() < toast_until) {
            const int w = text_width_logical(toast.c_str());
            draw_text(c, (640 - w) / 2, 4, toast.c_str(), 0x00ffd870);
        }

        const Page &pg = pages_[page_];
        for (size_t i = 0; i < pg.rects.size(); ++i) {
            const KeyRect &kr = pg.rects[i];
            bool pressed = false;
            for (int s = 0; s < 10; ++s)
                if (slots_[s].mode == Slot::Key && slots_[s].page == page_ && slots_[s].key == (int)i) pressed = true;
            fill_rect(c, kr.x, kr.y, kr.w, kr.h, pressed ? 0x003a6cb8 : 0x00253140);
            stroke_rect(c, kr.x, kr.y, kr.w, kr.h, 1.0, pressed ? 0x0078a8f0 : 0x00405062);
            const int tw = text_width_logical(kr.def.label);
            draw_text(c, kr.x + (kr.w - tw) / 2.0, kr.y + (kr.h - 16.0) / 2.0, kr.def.label,
                      pressed ? 0x00ffffff : 0x00d8e2ee);
        }

        // touchpad
        fill_rect(c, kPadX, kPadY, kPadW, kPadH, 0x0018222e);
        stroke_rect(c, kPadX, kPadY, kPadW, kPadH, 1.0, 0x00405062);
        draw_text(c, kPadX + kPadW / 2 - 32, kPadY + kPadH / 2 - 8, "Touchpad", 0x004c5e72);

        // mouse buttons
        const bool ldown = any_mouse(1), rdown = any_mouse(2);
        fill_rect(c, kMouseX, kMouseLY, kMouseW, kMouseH, ldown ? 0x003a6cb8 : 0x00253140);
        stroke_rect(c, kMouseX, kMouseLY, kMouseW, kMouseH, 1.0, 0x00405062);
        draw_text(c, kMouseX + (kMouseW - 56) / 2.0, kMouseLY + (kMouseH - 16) / 2.0, "L-Click", 0x00d8e2ee);
        fill_rect(c, kMouseX, kMouseRY, kMouseW, kMouseH, rdown ? 0x003a6cb8 : 0x00253140);
        stroke_rect(c, kMouseX, kMouseRY, kMouseW, kMouseH, 1.0, 0x00405062);
        draw_text(c, kMouseX + (kMouseW - 56) / 2.0, kMouseRY + (kMouseH - 16) / 2.0, "R-Click", 0x00d8e2ee);

        // page tabs
        for (int i = 0; i < 3; ++i) {
            const bool act = (page_ == i);
            fill_rect(c, kTabX, kTabY[i], kTabW, kTabH, act ? 0x003a6cb8 : 0x00253140);
            stroke_rect(c, kTabX, kTabY[i], kTabW, kTabH, 1.0, act ? 0x0078a8f0 : 0x00405062);
            const int tw = text_width_logical(pages_[i].name.c_str());
            draw_text(c, kTabX + (kTabW - tw) / 2.0, kTabY[i] + (kTabH - 16) / 2.0, pages_[i].name.c_str(),
                      act ? 0x00ffffff : 0x00c8d4e2);
        }
    }

    void update_fps()
    {
        const double t = now_sec();
        if (t - fps_t0_ >= 1.0) {
            fps = (double)(frames - fps_frames_) / (t - fps_t0_);
            fps_frames_ = frames;
            fps_t0_ = t;
        }
    }

    int page() const { return page_; }

private:
    struct Slot {
        enum Mode { None, Key, Pad, MouseBtn, Tab } mode = None;
        int key = -1;
        int page = -1;
        unsigned char code = 0;
        bool chord = false;
        bool moved = false;
        int mbtn = 0;
        double lx = 0, ly = 0, last_x = 0, last_y = 0, start_x = 0, start_y = 0, t0 = 0;
        double fx = 0, fy = 0;
    };

    bool any_mouse(int btn) const
    {
        for (int s = 0; s < 10; ++s)
            if (slots_[s].mode == Slot::MouseBtn && slots_[s].mbtn == btn) return true;
        return false;
    }

    void press_key(int s, int idx)
    {
        const KeyDef &k = pages_[page_].rects[idx].def;
        slots_[s].key = idx;
        slots_[s].page = page_;
        slots_[s].code = k.code;
        slots_[s].chord = k.chord;
        if (k.chord) core_->key(0x70, true);
        core_->key(k.code, true);
    }

    void release_key(int s)
    {
        Slot &sl = slots_[s];
        if (sl.mode != Slot::Key) return;
        if (sl.key >= 0) core_->key(sl.code, false);
        if (sl.chord) core_->key(0x70, false);
        sl.key = -1;
        sl.chord = false;
    }

    Options &o_;
    kairo::MachineCore *core_;
    std::vector<Page> pages_;
    int page_ = 0;
    bool trace_ = true;
    const KmsDisplay *disp_ = nullptr;
    Slot slots_[10];
    bool f_down_ = false;
    double stick_fx_ = 0, stick_fy_ = 0;
    std::string state_dir_;
    double fps_t0_ = 0;
    uint64_t fps_frames_ = 0;
    std::vector<uint32_t> ui_cache_;
    uint64_t ui_sig_ = 0, ui_buf_sig_[3] = {0, 0, 0};
    int ui_w_ = 0, ui_h_ = 0;
    std::vector<uint16_t> top_prev_;
    int top_w_ = 0, top_h_ = 0;
    uint64_t top_gen_ = 0, top_buf_gen_[3] = {0, 0, 0};
};

bool App::write_bmp_top(const KmsDisplay &disp, std::string &err)
{
    const int w = disp.width(0), h = disp.height(0);
    const uint32_t *px = disp.front_pixels(0);
    const int pitch = disp.width(0); // unused
    (void)pitch;
    const std::string dir = o_.screenshots;
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::time_t t = std::time(nullptr);
    std::tm tmv{};
#ifdef _WIN32
    localtime_s(&tmv, &t);
#else
    localtime_r(&t, &tmv);
#endif
    char name[64];
    std::strftime(name, sizeof(name), "pc98-%Y%m%d-%H%M%S.bmp", &tmv);
    const std::string path = dir + "/" + name;
    FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) { err = "cannot write " + path; return false; }
    const int rowbytes = (w * 3 + 3) & ~3;
    const uint32_t filesize = 54 + (uint32_t)rowbytes * (uint32_t)h;
    uint8_t hdr[54] = {0};
    hdr[0] = 'B'; hdr[1] = 'M';
    std::memcpy(hdr + 2, &filesize, 4);
    const uint32_t off = 54;
    std::memcpy(hdr + 10, &off, 4);
    const uint32_t bis = 40;
    std::memcpy(hdr + 14, &bis, 4);
    const int32_t ww = w, hh = h;
    std::memcpy(hdr + 18, &ww, 4);
    std::memcpy(hdr + 22, &hh, 4);
    const uint16_t planes = 1, bpp = 24;
    std::memcpy(hdr + 26, &planes, 2);
    std::memcpy(hdr + 28, &bpp, 2);
    const uint32_t imgsize = (uint32_t)rowbytes * (uint32_t)h;
    std::memcpy(hdr + 34, &imgsize, 4);
    std::fwrite(hdr, 1, sizeof(hdr), f);
    std::vector<uint8_t> row(rowbytes, 0);
    for (int y = h - 1; y >= 0; --y) {
        const uint32_t *src = px + (size_t)y * w;
        for (int x = 0; x < w; ++x) {
            const uint32_t p = src[x];
            row[x * 3 + 0] = (uint8_t)(p & 0xff);
            row[x * 3 + 1] = (uint8_t)((p >> 8) & 0xff);
            row[x * 3 + 2] = (uint8_t)((p >> 16) & 0xff);
        }
        std::fwrite(row.data(), 1, row.size(), f);
    }
    std::fclose(f);
    g_log.line("kairo98: screenshot %s", path.c_str());
    return true;
}

// ---------------------------------------------------------------- evdev input

int evdev_open(const std::string &path)
{
    return ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
}

class InputDev {
public:
    int pad_fd = -1, touch_fd = -1;
    bool touch_is_mt = false;
    int tminx = 0, tmaxx = 639, tminy = 0, tmaxy = 479;
    bool stick_ok = false;
    int sx_min = 0, sx_max = 0, sy_min = 0, sy_max = 0;
    double stick_x = 0, stick_y = 0;

    ~InputDev()
    {
        if (pad_fd >= 0) ::close(pad_fd);
        if (touch_fd >= 0) ::close(touch_fd);
    }

    bool open_pad(std::string &err)
    {
        int fallback = -1;
        for (int i = 0; i < 32; ++i) {
            char path[64];
            std::snprintf(path, sizeof(path), "/dev/input/event%d", i);
            int fd = evdev_open(path);
            if (fd < 0) continue;
            char name[256] = {0};
            ::ioctl(fd, EVIOCGNAME(sizeof(name)), name);
            if (std::strstr(name, "rocknix-singleadc-joypad")) {
                if (fallback >= 0) ::close(fallback);
                pad_fd = fd;
                break;
            }
            if (fallback < 0) {
                unsigned long keybits[(KEY_MAX / 8 / sizeof(long)) + 2] = {0};
                if (::ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keybits)), keybits) >= 0) {
                    auto has = [&](int code) { return (keybits[code / (8 * sizeof(long))] >> (code % (8 * sizeof(long)))) & 1UL; };
                    if (has(BTN_SOUTH) && has(BTN_EAST) && has(BTN_START)) fallback = fd;
                    else ::close(fd);
                } else {
                    ::close(fd);
                }
            } else {
                ::close(fd);
            }
        }
        if (pad_fd < 0) pad_fd = fallback;
        if (pad_fd < 0) { err = "no gamepad evdev device"; return false; }
        struct input_absinfo ai{};
        if (::ioctl(pad_fd, EVIOCGABS(ABS_X), &ai) == 0 && ai.maximum > ai.minimum &&
            ::ioctl(pad_fd, EVIOCGABS(ABS_Y), &ai) == 0) {
            struct input_absinfo ax{}, ay{};
            ::ioctl(pad_fd, EVIOCGABS(ABS_X), &ax);
            ::ioctl(pad_fd, EVIOCGABS(ABS_Y), &ay);
            if (ax.maximum > ax.minimum && ay.maximum > ay.minimum) {
                sx_min = ax.minimum; sx_max = ax.maximum;
                sy_min = ay.minimum; sy_max = ay.maximum;
                stick_ok = true;
            }
        }
        return true;
    }

    bool open_touch(std::string &err)
    {
        const char *want = std::getenv("BANANA_TOUCH");
        if (!want || !*want) want = "fe5e0000.i2c";
        int fallback = -1;
        for (int i = 0; i < 32; ++i) {
            char path[64];
            std::snprintf(path, sizeof(path), "/dev/input/event%d", i);
            int fd = evdev_open(path);
            if (fd < 0) continue;
            char syspath[256];
            std::snprintf(syspath, sizeof(syspath), "/sys/class/input/event%d", i);
            char real[512];
            ssize_t n = ::readlink(syspath, real, sizeof(real) - 1);
            if (n > 0) {
                real[n] = 0;
                if (std::strstr(real, want)) {
                    if (fallback >= 0) ::close(fallback);
                    touch_fd = fd;
                    break;
                }
            }
            if (fallback < 0) {
                unsigned long absbits[(ABS_MAX / 8 / sizeof(long)) + 2] = {0};
                if (::ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits) >= 0) {
                    auto has = [&](int code) { return (absbits[code / (8 * sizeof(long))] >> (code % (8 * sizeof(long)))) & 1UL; };
                    if (has(ABS_MT_POSITION_X) && has(ABS_MT_POSITION_Y)) fallback = fd;
                    else ::close(fd);
                } else {
                    ::close(fd);
                }
            } else {
                ::close(fd);
            }
        }
        if (touch_fd < 0) touch_fd = fallback;
        if (touch_fd < 0) { err = "no touchscreen evdev device"; return false; }

        unsigned long absbits[(ABS_MAX / 8 / sizeof(long)) + 2] = {0};
        ::ioctl(touch_fd, EVIOCGBIT(EV_ABS, sizeof(absbits)), absbits);
        auto has = [&](int code) { return (absbits[code / (8 * sizeof(long))] >> (code % (8 * sizeof(long)))) & 1UL; };
        touch_is_mt = has(ABS_MT_POSITION_X) && has(ABS_MT_POSITION_Y) && has(ABS_MT_TRACKING_ID);

        struct input_absinfo ax{}, ay{};
        if (touch_is_mt) {
            ::ioctl(touch_fd, EVIOCGABS(ABS_MT_POSITION_X), &ax);
            ::ioctl(touch_fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay);
        } else {
            ::ioctl(touch_fd, EVIOCGABS(ABS_X), &ax);
            ::ioctl(touch_fd, EVIOCGABS(ABS_Y), &ay);
        }
        tminx = ax.minimum; tmaxx = ax.maximum;
        tminy = ay.minimum; tmaxy = ay.maximum;
        if (tmaxx <= tminx) { tminx = 0; tmaxx = 639; }
        if (tmaxy <= tminy) { tminy = 0; tmaxy = 479; }
        g_log.line("kairo98: touch %s %s x[%d..%d] y[%d..%d]", touch_is_mt ? "MT" : "single", want,
                   tminx, tmaxx, tminy, tmaxy);
        return true;
    }

    template <class T>
    void process_pad(T &app)
    {
        if (pad_fd < 0) return;
        struct input_event ev;
        while (::read(pad_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_KEY) {
                app.pad_key(ev.code, ev.value != 0);
            } else if (ev.type == EV_ABS) {
                if (ev.code == ABS_X && stick_ok)
                    stick_x = std::clamp(((double)ev.value - (sx_min + sx_max) / 2.0) / ((sx_max - sx_min) / 2.0), -1.0, 1.0);
                else if (ev.code == ABS_Y && stick_ok)
                    stick_y = std::clamp(((double)ev.value - (sy_min + sy_max) / 2.0) / ((sy_max - sy_min) / 2.0), -1.0, 1.0);
            }
        }
        app.apply_stick(stick_x, stick_y);
    }

    template <class T>
    void process_touch(T &app)
    {
        if (touch_fd < 0) return;
        struct input_event ev;
        if (touch_is_mt) {
            while (::read(touch_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_ABS) {
                    switch (ev.code) {
                    case ABS_MT_SLOT:
                        if (ev.value >= 0 && ev.value < 10) cur_slot_ = ev.value;
                        break;
                    case ABS_MT_POSITION_X:
                        mt_[cur_slot_].rx = ev.value;
                        mt_[cur_slot_].moved = true;
                        break;
                    case ABS_MT_POSITION_Y:
                        mt_[cur_slot_].ry = ev.value;
                        mt_[cur_slot_].moved = true;
                        break;
                    case ABS_MT_TRACKING_ID:
                        if (ev.value >= 0) {
                            mt_[cur_slot_].down_pending = true;
                            mt_[cur_slot_].up_pending = false;
                            mt_[cur_slot_].moved = true;
                        } else {
                            mt_[cur_slot_].up_pending = true;
                            mt_[cur_slot_].down_pending = false;
                        }
                        break;
                    default: break;
                    }
                } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                    for (int i = 0; i < 10; ++i) {
                        if (mt_[i].up_pending) {
                            mt_[i].up_pending = false;
                            if (mt_[i].active) { mt_[i].active = false; app.touch_up(i); }
                            mt_[i].moved = false;
                        }
                    }
                    for (int i = 0; i < 10; ++i) {
                        if (mt_[i].down_pending) {
                            mt_[i].down_pending = false;
                            mt_[i].active = true;
                            mt_[i].moved = false;
                            app.touch_down(i, to_lx(mt_[i].rx), to_ly(mt_[i].ry));
                        } else if (mt_[i].active && mt_[i].moved) {
                            app.touch_move(i, to_lx(mt_[i].rx), to_ly(mt_[i].ry));
                        }
                        mt_[i].moved = false;
                    }
                }
            }
        } else {
            while (::read(touch_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_ABS) {
                    if (ev.code == ABS_X) { single_x_ = ev.value; single_moved_ = true; }
                    else if (ev.code == ABS_Y) { single_y_ = ev.value; single_moved_ = true; }
                } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH) {
                    single_btn_ = ev.value != 0;
                    single_pending_ = true;
                } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                    if (single_btn_) {
                        if (!single_active_) {
                            single_active_ = true;
                            app.touch_down(0, to_lx(single_x_), to_ly(single_y_));
                        } else if (single_moved_) {
                            app.touch_move(0, to_lx(single_x_), to_ly(single_y_));
                        }
                    } else if (single_active_ || single_pending_) {
                        single_active_ = false;
                        app.touch_up(0);
                    }
                    single_pending_ = false;
                    single_moved_ = false;
                }
            }
        }
    }

private:
    struct MtSlot {
        bool active = false, down_pending = false, up_pending = false, moved = false;
        int rx = 0, ry = 0;
    };
    MtSlot mt_[10];
    int cur_slot_ = 0;
    int single_x_ = 0, single_y_ = 0;
    bool single_btn_ = false, single_pending_ = false, single_active_ = false, single_moved_ = false;

    double to_lx(int raw) const
    {
        double v = (double)(raw - tminx) / (double)(tmaxx - tminx) * kCanvasW;
        return std::clamp(v, 0.0, kCanvasW - 0.001);
    }
    double to_ly(int raw) const
    {
        double v = (double)(raw - tminy) / (double)(tmaxy - tminy) * kCanvasH;
        return std::clamp(v, 0.0, kCanvasH - 0.001);
    }
};

// ---------------------------------------------------------------- options

void usage(const char *prog)
{
    std::fprintf(stderr,
        "usage: %s [disk-image] [options]\n"
        "  (no disk-image: list the PC-98 images in /data/roms/pc98 and let the player pick one)\n"
        "  --firmware DIR   bios/font folder (default $KAIRO98_DATA/firmware or /data/kairo98/firmware)\n"
        "  --home DIR       private folder for the core (default .../home)\n"
        "  --font PATH      FONT.BMP path (default built-in kairo98-font.bmp)\n"
        "  --states DIR     save-state root (default /data/states/pc98)\n"
        "  --screenshots DIR (default /data/screenshots)\n"
        "  --log PATH       log file\n"
        "  --floppy-b PATH  second floppy\n"
        "  --cd PATH        CD image\n"
        "  --headless       run without display/input/audio (test)\n"
        "  --frames N       headless frame count\n"
        "  --no-audio       don't open ALSA\n"
        "  --skip-memory-check on|off\n"
        "  --own-bios on|off\n",
        prog);
}

bool file_exists(const std::string &p)
{
    struct stat st;
    return ::stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}

bool read_conf(Options &o, const std::string &path)
{
    FILE *f = std::fopen(path.c_str(), "r");
    if (!f) return false;
    char line[256];
    while (std::fgets(line, sizeof(line), f)) {
        char *hash = std::strchr(line, '#');
        if (hash) *hash = 0;
        char key[64], val[128];
        if (std::sscanf(line, " %63[^= \t] = %127s", key, val) != 2) continue;
        const std::string k(key), v(val);
        if (k == "baseClock") o.base_clock = std::atoi(val);
        else if (k == "gdcClock") o.gdc_clock = std::atoi(val);
        else if (k == "cpuMultiple") o.cpu_multiple = std::atoi(val);
        else if (k == "autoClock") o.auto_clock = v != "off";
        else if (k == "skipMemoryCheck") o.skip_mem_check = v != "off";
        else if (k == "ownBios") o.own_bios = v == "on";
    }
    std::fclose(f);
    return true;
}

bool is_hdd_ext(const std::string &ext)
{
    // The core mounts the hard disk on the SASI interface (np2cfg.sasihdd): hdi, nhd, thd and slh only.
    return ext == "hdi" || ext == "nhd" || ext == "thd" || ext == "slh";
}

bool is_cd_ext(const std::string &ext)
{
    return ext == "cue" || ext == "iso" || ext == "ccd" || ext == "cdm" || ext == "mds" || ext == "nrg" || ext == "chd";
}

std::string lower_ext(const std::string &path)
{
    std::string ext = fs::path(path).extension().string();
    if (!ext.empty() && ext[0] == '.') ext.erase(0, 1);
    for (char &c : ext) c = (char)std::tolower((unsigned char)c);
    return ext;
}

// ---------------------------------------------------------------- game picker
// Started from the Apps shelf (no image argument) the app lists the PC-98 disk images found
// under the card's roms folder; picking one boots it.  The [pc98] system entry on the main
// menu passes the image directly and never comes here.
bool is_pc98_ext(const std::string &ext)
{
    static const char *kExts[] = {"hdi", "nhd", "thd", "slh", "fdi", "fdd", "d88", "88d", "d98", "98d",
                                  "dcp", "dcu", "nfd", "hdm", "xdf", "cue", "ccd", "cdm", "mds", "nrg",
                                  "iso", "chd"};
    for (const char *e : kExts)
        if (ext == e) return true;
    return false;
}

std::string ascii_label(const std::string &s, size_t max_chars)
{
    std::string out;
    for (unsigned char c : s) {
        if (out.size() >= max_chars) break;
        out.push_back(c >= 0x20 && c < 0x7f ? (char)c : '?');
    }
    return out;
}

struct RomEntry {
    std::string path;
    std::string label;
};

struct Picker {
    std::vector<RomEntry> items;
    int sel = 0;
    int scroll = 0;
    bool quit = false;
    bool accepted = false;
    int touch_action = -1;

    // bottom-panel touch buttons (logical 640x480 canvas coordinates)
    static void button_rect(int i, double &x, double &y, double &w, double &h)
    {
        switch (i) {
        case 0: x = 24; y = 236; w = 288; h = 104; break;   // UP
        case 1: x = 328; y = 236; w = 288; h = 104; break;  // DOWN
        case 2: x = 24; y = 356; w = 400; h = 100; break;   // PLAY
        default: x = 440; y = 356; w = 176; h = 100; break; // EXIT
        }
    }

    static bool in_rect(double lx, double ly, double x, double y, double w, double h)
    {
        return lx >= x && ly >= y && lx <= x + w && ly <= y + h;
    }

    int hit_button(double lx, double ly) const
    {
        for (int i = 0; i < 4; ++i) {
            double x, y, w, h;
            button_rect(i, x, y, w, h);
            if (in_rect(lx, ly, x, y, w, h)) return i;
        }
        return -1;
    }

    void scan()
    {
        items.clear();
        std::vector<std::string> roots;
        const char *env = std::getenv("KAIRO98_ROMS");
        if (env && *env) {
            std::string cur;
            for (const char *p = env; ; ++p) {
                if (*p == ':' || *p == 0) {
                    if (!cur.empty()) roots.push_back(cur);
                    cur.clear();
                    if (!*p) break;
                } else {
                    cur.push_back(*p);
                }
            }
        } else {
            roots = {"/data/roms/pc98", "/roms/pc98"};
        }
        std::string found_in;
        for (const std::string &root : roots) {
            std::error_code ec;
            if (!fs::is_directory(root, ec)) continue;
            if (!found_in.empty()) found_in += ":";
            found_in += root;
            fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
            for (; !ec && it != end; it.increment(ec)) {
                const fs::path &p = it->path();
                const std::string name = p.filename().string();
                const bool dir = it->is_directory(ec);
                if (!name.empty() && name[0] == '.') {
                    if (dir) it.disable_recursion_pending();
                    continue;
                }
                if (dir && it.depth() >= 3) {
                    it.disable_recursion_pending();
                    continue;
                }
                if (dir || !it->is_regular_file(ec)) continue;
                if (!is_pc98_ext(lower_ext(p.string()))) continue;
                RomEntry e;
                e.path = fs::absolute(p, ec).string();
                e.label = fs::relative(p, root, ec).generic_string();
                if (e.label.empty()) e.label = name;
                items.push_back(std::move(e));
            }
        }
        std::sort(items.begin(), items.end(), [](const RomEntry &a, const RomEntry &b) {
            std::string la = a.label, lb = b.label;
            for (char &c : la) c = (char)std::tolower((unsigned char)c);
            for (char &c : lb) c = (char)std::tolower((unsigned char)c);
            return la < lb;
        });
        if (found_in.empty()) found_in = "(no roms folder)";
        g_log.line("kairo98: picker: %zu images in %s", items.size(), found_in.c_str());
    }

    void act(int i) // 0 UP, 1 DOWN, 2 PLAY, 3 EXIT
    {
        const int n = (int)items.size();
        if (i == 0 && n > 0) sel = (sel + n - 1) % n;
        else if (i == 1 && n > 0) sel = (sel + 1) % n;
        else if (i == 2 && n > 0) accepted = true;
        else if (i == 3) quit = true;
    }

    void pad_key(int code, bool down)
    {
        if (!down) return;
        switch (code) {
        case BTN_DPAD_UP: act(0); break;
        case BTN_DPAD_DOWN: act(1); break;
        case BTN_DPAD_LEFT: for (int k = 0; k < 10; ++k) act(0); break;
        case BTN_DPAD_RIGHT: for (int k = 0; k < 10; ++k) act(1); break;
        case BTN_EAST: case BTN_START: act(2); break;
        case BTN_SOUTH: case BTN_SELECT: act(3); break;
        default: break;
        }
    }

    void apply_stick(double, double) {}

    void touch_down(int s, double lx, double ly)
    {
        if (s != 0) return;
        touch_action = hit_button(lx, ly);
    }

    void touch_move(int, double, double) {}

    void touch_up(int s)
    {
        if (s != 0) return;
        if (touch_action >= 0) {
            const int a = touch_action;
            touch_action = -1;
            act(a);
        }
    }

    void draw(Canvas &top, Canvas &bottom)
    {
        const int n = (int)items.size();
        // top panel: the list
        fill_phys(top, 0, 0, top.w, top.h, 0x00101620);
        fill_rect(top, 0, 0, 640, 46, 0x001b2736);
        fill_rect(top, 0, 44, 640, 2, 0x00c8503c);
        draw_text(top, 18, 14, "PC-98 GAME LIBRARY", 0x00d6e0ee, 2.0);
        char buf[128];
        if (n > 0) {
            std::snprintf(buf, sizeof(buf), "%d/%d", sel + 1, n);
            draw_text(top, 640 - 18 - (int)std::strlen(buf) * 16, 14, buf, 0x0078e0b0, 2.0);
            const int rows = 10;
            if (sel < scroll) scroll = sel;
            if (sel >= scroll + rows) scroll = sel - rows + 1;
            if (scroll > n - rows) scroll = std::max(0, n - rows);
            for (int r = 0; r < rows && scroll + r < n; ++r) {
                const int idx = scroll + r;
                const double y = 62 + r * 36;
                if (idx == sel) {
                    fill_rect(top, 12, y, 616, 34, 0x003a6cb8);
                    fill_rect(top, 12, y, 4, 34, 0x00f0c060);
                }
                const std::string lab = ascii_label(items[idx].label, 34);
                std::snprintf(buf, sizeof(buf), "%s%s", idx == sel ? "> " : "  ", lab.c_str());
                draw_text(top, 24, y + 3, buf, idx == sel ? 0x00ffffff : 0x00c8d4e2, 2.0);
            }
            draw_text(top, 16, 440, "D-PAD choose   A/START play   B exit", 0x00687a90, 1.0);
        } else {
            draw_text(top, 24, 100, "NO PC-98 DISK IMAGES FOUND", 0x00e8c050, 2.0);
            draw_text(top, 24, 150, "Put .hdi .nhd .thd .fdi .fdd .d88 .iso .chd", 0x00c8d4e2, 1.0);
            draw_text(top, 24, 172, "into /data/roms/pc98/ and start again.", 0x00c8d4e2, 1.0);
            draw_text(top, 16, 440, "B / EXIT to leave", 0x00687a90, 1.0);
        }
        // bottom panel: touch buttons and the selected name
        fill_phys(bottom, 0, 0, bottom.w, bottom.h, 0x00101620);
        fill_rect(bottom, 0, 0, 640, 24, 0x001b2736);
        draw_text(bottom, 6, 4, "BananOS-PC98", 0x00d6e0ee);
        draw_text(bottom, 150, 4, "GAME PICKER", 0x0078e0b0);
        if (n > 0) {
            const std::string lab = ascii_label(items[sel].label, 64);
            draw_text(bottom, 12, 40, lab.c_str(), 0x00ffd870);
        } else {
            draw_text(bottom, 12, 40, "no images", 0x00ffd870);
        }
        static const char *kNames[4] = {"UP", "DOWN", "PLAY", "EXIT"};
        for (int i = 0; i < 4; ++i) {
            double x, y, w, h;
            button_rect(i, x, y, w, h);
            const bool hot = (touch_action == i);
            fill_rect(bottom, x, y, w, h, hot ? 0x003a6cb8 : 0x00253140);
            stroke_rect(bottom, x, y, w, h, 2.0, hot ? 0x0078a8f0 : 0x00405062);
            const int tw = text_width_logical(kNames[i], 2.0);
            draw_text(bottom, x + (w - tw) / 2.0, y + (h - 32.0) / 2.0, kNames[i],
                      hot ? 0x00ffffff : 0x00d8e2ee, 2.0);
        }
        draw_text(bottom, 24, 460, "or: D-PAD move  A/START play  B exit", 0x00687a90, 1.0);
    }

    const std::string &chosen() const { return items[sel].path; }
};

} // namespace

int main(int argc, char **argv)
{
    Options o;
    const char *env_data = std::getenv("KAIRO98_DATA");
    o.data_dir = env_data && *env_data ? env_data : "/data/kairo98";

    std::string arg_firmware, arg_home, arg_font, arg_states, arg_log, arg_shots;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto need = [&](const char *name) -> std::string {
            if (i + 1 >= argc) { std::fprintf(stderr, "%s needs a value\n", name); std::exit(2); }
            return argv[++i];
        };
        if (a == "--headless") o.headless = true;
        else if (a == "--no-audio") o.no_audio = true;
        else if (a == "--frames") o.frames = std::atoi(need("--frames").c_str());
        else if (a == "--firmware") arg_firmware = need("--firmware");
        else if (a == "--home") arg_home = need("--home");
        else if (a == "--font") arg_font = need("--font");
        else if (a == "--states") arg_states = need("--states");
        else if (a == "--screenshots") arg_shots = need("--screenshots");
        else if (a == "--log") arg_log = need("--log");
        else if (a == "--floppy-b") o.floppy_b = need("--floppy-b");
        else if (a == "--cd") o.cd = need("--cd");
        else if (a == "--skip-memory-check") o.skip_mem_check = need("--skip-memory-check") != "off";
        else if (a == "--own-bios") o.own_bios = need("--own-bios") == "on";
        else if (a == "-h" || a == "--help") { usage(argv[0]); return 0; }
        else if (!a.empty() && a[0] == '-') { std::fprintf(stderr, "unknown option %s\n", a.c_str()); return 2; }
        else if (o.rom.empty()) o.rom = a;
        else { std::fprintf(stderr, "unexpected argument %s\n", a.c_str()); return 2; }
    }
    if (o.rom.empty() && o.headless) { usage(argv[0]); return 2; }

    o.firmware = arg_firmware.empty() ? o.data_dir + "/firmware" : arg_firmware;
    o.home = arg_home.empty() ? o.data_dir + "/home" : arg_home;
    o.states_root = arg_states.empty() ? "/data/states/pc98" : arg_states;
    o.screenshots = arg_shots.empty() ? "/data/screenshots" : arg_shots;
    o.log_path = arg_log;
    if (o.log_path.empty()) {
        const char *e = std::getenv("KAIRO98_LOG");
        if (e && *e) o.log_path = e;
        else if (fs::exists("/data/banana/logs")) o.log_path = "/data/banana/logs/kairo98/kairo98.log";
    }
    g_log.open(o.log_path);

    // No SA_RESTART: poll() returns EINTR so the loop sees g_quit promptly.
    struct sigaction sa{};
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    for (int sig : {SIGINT, SIGTERM, SIGHUP, SIGUSR1}) ::sigaction(sig, &sa, nullptr);

    // Display and input come up before the core so the game picker can run without one:
    // the Apps shelf starts the app with no image argument, the [pc98] system passes one.
    KmsDisplay disp;
    InputDev in;
    if (!o.headless) {
        std::string derr;
        if (!disp.open(derr)) {
            g_log.line("kairo98: display: %s", derr.c_str());
            return 1;
        }
        std::string ierr;
        if (!in.open_pad(ierr)) g_log.line("kairo98: input: %s", ierr.c_str());
        if (!in.open_touch(ierr)) g_log.line("kairo98: touch: %s", ierr.c_str());
        if (o.rom.empty()) {
            Picker picker;
            picker.scan();
            for (;;) {
                in.process_pad(picker);
                in.process_touch(picker);
                if (g_quit) return 0;
                if (picker.accepted || picker.quit) break;
                Canvas top{disp.back(0), disp.width(0), disp.height(0), disp.width(0) / kCanvasW};
                Canvas bottom{disp.back(1), disp.width(1), disp.height(1), disp.width(1) / kCanvasW};
                picker.draw(top, bottom);
                disp.present();
            }
            if (!picker.accepted) return 0;
            o.rom = picker.chosen();
            g_log.line("kairo98: picker chose %s", o.rom.c_str());
        }
    }

    if (arg_font.empty()) {
        // As Kairo98 chooses: a FONT.BMP beside the game, then the player's font.bmp in the firmware
        // folder, then the built-in kairo98-font.bmp.
        const std::string gdir = fs::path(o.rom).parent_path().string();
        for (const std::string &cand : {(gdir.empty() ? std::string(".") : gdir) + "/FONT.BMP",
                                        (gdir.empty() ? std::string(".") : gdir) + "/font.bmp",
                                        o.firmware + "/font.bmp",
                                        o.firmware + "/FONT.BMP",
                                        o.data_dir + "/kairo98-font.bmp",
                                        std::string("/usr/share/kairo98/kairo98-font.bmp"),
                                        o.firmware + "/kairo98-font.bmp",
                                        std::string(KAIRO98_FONT_PATH)}) {
            if (file_exists(cand)) { arg_font = cand; break; }
        }
    }
    if (arg_font.empty()) {
        g_log.line("kairo98: FONT.BMP not found (looked in %s, /usr/share/kairo98, %s)",
                   o.data_dir.c_str(), KAIRO98_FONT_PATH);
        return 1;
    }
    o.font = arg_font;

    read_conf(o, o.data_dir + "/kairo98.conf");
    if (o.base_clock != 20 && o.base_clock != 25) o.base_clock = 25;
    if (o.gdc_clock != 25 && o.gdc_clock != 50) o.gdc_clock = 50;
    if (o.cpu_multiple < 1 || o.cpu_multiple > 20) o.cpu_multiple = 20;

    // media slots: floppy A, floppy B, CD, hard disk
    std::string fa, fb = o.floppy_b, cd = o.cd, hdd;
    const std::string ext = lower_ext(o.rom);
    if (is_hdd_ext(ext)) hdd = o.rom;
    else if (is_cd_ext(ext)) cd = o.rom;
    else fa = o.rom;

    std::error_code ec;
    fs::create_directories(o.firmware, ec);
    fs::create_directories(o.home, ec);

    kairo::Launch launch;
    launch.firmware = o.firmware;
    launch.home = o.home;
    launch.media = {fa, fb, cd, hdd};
    launch.settings = {
        {"font", o.font},
        {"baseClock", std::to_string(o.base_clock)},
        {"gdcClock", std::to_string(o.gdc_clock)},
        {"cpuMultiple", std::to_string(o.cpu_multiple)},
        {"skipMemoryCheck", o.skip_mem_check ? "on" : "off"},
        {"ownBios", o.own_bios ? "on" : "off"},
        {"midiOut", "none"},
    };

    std::string error;
    std::unique_ptr<kairo::MachineCore> core = kairo::create_core(launch, error);
    if (!core) {
        g_log.line("kairo98: cannot start %s: %s", o.rom.c_str(), error.c_str());
        return 1;
    }
    g_log.line("kairo98: started %s (media: fa='%s' fb='%s' cd='%s' hdd='%s')", o.rom.c_str(),
               fa.c_str(), fb.c_str(), cd.c_str(), hdd.c_str());

    if (o.headless) {
        std::vector<int16_t> audio(8192 * 2);
        uint64_t audio_frames = 0;
        for (int i = 0; i < o.frames; ++i) {
            if (!core->run_frame()) break;
            for (;;) {
                const uint32_t n = core->read_audio(audio.data(), 8192);
                if (!n) break;
                audio_frames += n;
            }
        }
        uint32_t w = 0, h = 0;
        const uint8_t *px = core->frame(w, h);
        g_log.line("kairo98: headless frames=%d %ux%u sig=%016llx audio=%llu details=%s",
                   o.frames, w, h, (unsigned long long)core->screen_signature(),
                   (unsigned long long)audio_frames, core->details().c_str());
        (void)px;
        const std::string ce = core->close();
        if (!ce.empty()) g_log.line("kairo98: close: %s", ce.c_str());
        return core->error().empty() ? 0 : 1;
    }

    AlsaOut audio;
    if (!o.no_audio) {
        std::string aerr;
        if (audio.open(aerr, 15, 100)) {
            g_log.line("kairo98: audio on (44.1 kHz S16 stereo)");
        } else {
            g_log.line("kairo98: audio not open yet, will keep retrying: %s", aerr.c_str());
        }
    }
    {
        const std::string gov = read_small_file("/sys/devices/system/cpu/cpufreq/policy0/scaling_governor");
        if (!gov.empty()) g_log.line("kairo98: cpu governor %s", gov.c_str());
        g_log.line("kairo98: cpu multiple %d (autoClock %s)", o.cpu_multiple, o.auto_clock ? "on" : "off");
    }

    App app(o, core.get());
    app.set_display(&disp);
    std::vector<int16_t> abuf(8192 * 2);
    double next = now_sec();
    uint64_t last_log = 0;
    double last_log_t = 0;
    const double t_start = now_sec();
    // per-frame time budget over the log window: where the milliseconds go
    double m_core = 0, m_audio = 0, m_wait = 0, m_draw = 0, m_submit = 0;
    int m_n = 0;
    // core-internal split of the above (ns counters and guest instruction count, cumulative)
    unsigned long long st_cpu = 0, st_evt = 0, st_draw = 0, st_fm = 0;
    unsigned long long ct_slices = 0, ct_insts = 0, ct_sti = 0, ct_skips = 0;
    auto snapshot_stages = [&](unsigned long long &cpu, unsigned long long &evt,
                               unsigned long long &draw, unsigned long long &fm,
                               unsigned long long &slices, unsigned long long &insts,
                               unsigned long long &sti, unsigned long long &skips) {
        kairo98_machine_stage_times(&cpu, &evt, &draw, &fm);
        kairo98_machine_counters(&slices, &insts, &sti, &skips);
    };
    snapshot_stages(st_cpu, st_evt, st_draw, st_fm, ct_slices, ct_insts, ct_sti, ct_skips);
    double audio_retry_t = 0;
    int audio_retry_fails = 0;
    // Adaptive CPU clock: frame work above this budget means the host cannot hold the 56.4 Hz
    // cadence (typically a game busy-waiting for a key at 50 MHz), so the CPU multiple is
    // stepped down - the guest slows, the picture stays smooth. With headroom for two samples
    // in a row it steps back up towards cpuMultiple. autoClock = off keeps the clock fixed.
    const int cpu_mul_min = std::min(o.cpu_multiple, 4);
    double gov_work = 0;
    int gov_frames = 0, gov_low = 0;

    while (!g_quit) {
        in.process_pad(app);
        in.process_touch(app);
        if (app.quit) break;

        const double t = now_sec();
        if (t >= next) {
            const auto run_one = [&]() -> bool {
                const double p0 = now_sec();
                if (!core->run_frame()) return false;
                ++app.frames;
                const double a0 = m_audio;
                for (;;) {
                    const uint32_t n = core->read_audio(abuf.data(), 8192);
                    if (!n) break;
                    if (!o.no_audio) {
                        const double q = now_sec();
                        audio.write(abuf.data(), n);
                        m_audio += now_sec() - q;
                    }
                }
                m_core += now_sec() - p0 - (m_audio - a0);
                return true;
            };
            if (!run_one()) {
                g_log.line("kairo98: run_frame: %s", core->error().c_str());
                break;
            }
            // fast-forward: run extra frames while behind schedule
            if (app.fast_forward) {
                for (int k = 0; k < 3; ++k) {
                    if (!run_one()) {
                        g_log.line("kairo98: run_frame: %s", core->error().c_str());
                        break;
                    }
                }
            }

            int fw = 0, fh = 0;
            kairo98_frame_size(&fw, &fh);
            const uint16_t *pix = kairo98_frame_pixels();

            // draw into the free buffer (the one not on screen and not flipping), then present
            const double w0 = now_sec();
            // top panel: the PC-98 picture
            Canvas top{disp.back(0), disp.width(0), disp.height(0), disp.width(0) / kCanvasW};
            app.draw_top(top, pix, fw, fh, disp.back_index(0));
            // bottom panel: keyboard + touchpad (or a status page when hidden)
            Canvas bottom{disp.back(1), disp.width(1), disp.height(1), disp.width(1) / kCanvasW};
            app.draw_bottom(bottom, disp.back_index(1));
            const double w1 = now_sec();
            disp.present(); // waits for the previous flip, then submits
            const double w2 = now_sec();
            m_draw += w1 - w0;
            m_submit += w2 - w1;
            ++m_n;
            // governor sample: the frame's own work (no flip wait, no fast-forward bursts)
            if (!app.fast_forward) {
                gov_work += w1 - t;
                ++gov_frames;
            }

            // The sound card was busy at start (or came up late): keep trying quietly once a
            // second instead of staying silent for the whole session.
            if (!o.no_audio && !audio.is_open() && t - audio_retry_t >= 1.0) {
                audio_retry_t = t;
                std::string aerr;
                if (audio.open(aerr, 1, 0)) {
                    g_log.line("kairo98: audio on (sound card became free)");
                } else if (++audio_retry_fails == 1 || audio_retry_fails % 30 == 0) {
                    g_log.line("kairo98: audio still unavailable (try %d): %s",
                               audio_retry_fails, aerr.c_str());
                }
            }

            app.update_fps();
            if (!app.fast_forward && gov_frames >= 24) {
                const double work_ms = gov_work / gov_frames * 1000.0;
                const int cur = kairo98_machine_multiple();
                if (o.auto_clock && work_ms > 16.3 && cur > cpu_mul_min) {
                    const int next_mul = std::max(cpu_mul_min, cur - 2);
                    kairo98_machine_set_multiple(next_mul);
                    g_log.line("kairo98: cpu multiple %d -> %d (work %.1f ms/f)", cur, next_mul, work_ms);
                    gov_low = 0;
                } else if (o.auto_clock && work_ms < 11.5) {
                    if (++gov_low >= 2 && cur < o.cpu_multiple) {
                        const int next_mul = std::min(o.cpu_multiple, cur + 2);
                        kairo98_machine_set_multiple(next_mul);
                        g_log.line("kairo98: cpu multiple %d -> %d (work %.1f ms/f, headroom)", cur, next_mul, work_ms);
                        gov_low = 0;
                    }
                } else if (o.auto_clock) {
                    gov_low = 0;
                }
                gov_work = 0;
                gov_frames = 0;
            }
            next += core->frame_seconds();
            if (next < t - 0.10) next = t + core->frame_seconds(); // after a sleep/wake gap
            if (app.latency_log_sec() && t - t_start > 10.0 && app.frames - last_log >= 560) {
                // fps: the last 1 s (shows dips); avg: throughput over the whole window, in fps
                const double avg = last_log_t > 0 ? (double)(app.frames - last_log) / (t - last_log_t) : 0.0;
                last_log = app.frames;
                last_log_t = t;
                unsigned long long c = 0, e = 0, dr = 0, fm = 0, sl = 0, in = 0, st = 0, sk = 0;
                snapshot_stages(c, e, dr, fm, sl, in, st, sk);
                const double frames = m_n > 0 ? (double)m_n : 1.0;
                const std::string freq = read_small_file("/sys/devices/system/cpu/cpufreq/policy0/scaling_cur_freq");
                char freq_text[24] = "-";
                if (!freq.empty())
                    std::snprintf(freq_text, sizeof(freq_text), "%.0fMHz", std::atol(freq.c_str()) / 1000.0);
                g_log.line("kairo98: t=%.0fs fps=%.2f avg=%.2f: core=%.1f audio=%.1f draw=%.1f submit=%.1f "
                           "[cpu=%.1f event=%.1f fm=%.1f inst=%.0fk] freq=%s mul=%d details=%s",
                           t - t_start, app.fps, avg,
                           m_core * 1000.0 / frames, m_audio * 1000.0 / frames,
                           m_draw * 1000.0 / frames, m_submit * 1000.0 / frames,
                           (double)(c - st_cpu) / 1e6 / frames, (double)(e - st_evt) / 1e6 / frames,
                           (double)(fm - st_fm) / 1e6 / frames, (double)(in - ct_insts) / 1000.0 / frames,
                           freq_text, kairo98_machine_multiple(), core->details().c_str());
                m_core = m_audio = m_wait = m_draw = m_submit = 0;
                m_n = 0;
                st_cpu = c; st_evt = e; st_draw = dr; st_fm = fm;
                ct_slices = sl; ct_insts = in; ct_sti = st; ct_skips = sk;
            }
        } else {
            const int timeout_ms = (int)std::clamp(std::ceil((next - t) * 1000.0), 0.0, 20.0);
            struct pollfd pf[2];
            int nf = 0;
            if (in.pad_fd >= 0) { pf[nf].fd = in.pad_fd; pf[nf].events = POLLIN; pf[nf].revents = 0; ++nf; }
            if (in.touch_fd >= 0) { pf[nf].fd = in.touch_fd; pf[nf].events = POLLIN; pf[nf].revents = 0; ++nf; }
            ::poll(pf, nf, std::max(timeout_ms, 0));
        }
    }

    if (audio.dropped())
        g_log.line("kairo98: audio dropped %llu frames (writer fell behind)",
                   (unsigned long long)audio.dropped());
    audio.close();
    // core close writes the hard disk cache back
    const std::string ce = core->close();
    if (!ce.empty()) g_log.line("kairo98: close: %s", ce.c_str());
    core.reset();
    disp.close();
    g_log.line("kairo98: exit (%llu frames)", (unsigned long long)app.frames);
    return 0;
}
