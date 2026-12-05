#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <wayland-client.h>
#include "wlr-screencopy-unstable-v1-client-protocol.h"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

namespace {

constexpr uint8_t MSG_VIDEO_CONFIG = 0x01;
constexpr uint8_t MSG_VIDEO_FRAME  = 0x02;
constexpr uint8_t MSG_PING         = 0x03;

constexpr uint8_t MSG_HELLO        = 0x10;
constexpr uint8_t MSG_TOUCH_FRAME  = 0x11;
constexpr uint8_t MSG_FRAME_ACK    = 0x12;
constexpr uint8_t MSG_PONG         = 0x13;
constexpr uint8_t MSG_START        = 0x14;
constexpr uint8_t MSG_REQUEST_IDR  = 0x15;

// Exit codes understood by usblinkd
constexpr int EXIT_OK          = 0;
constexpr int EXIT_DISCONNECT  = 2;
constexpr int EXIT_CAPTURE     = 3;
constexpr int EXIT_SETUP       = 4;

std::atomic<bool> g_running{true};
std::atomic<bool> g_want_idr{false};

void handle_sig(int) {
    g_running.store(false);
}

uint64_t now_us() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000ULL +
           static_cast<uint64_t>(ts.tv_nsec / 1000ULL);
}

inline void put_u16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}
inline void put_u32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFF);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}
inline void put_u64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>((v >> (i * 8)) & 0xFF);
}

inline uint16_t get_u16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}
inline uint32_t get_u32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}
inline uint64_t get_u64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(p[i]) << (i * 8);
    return v;
}

bool write_all(int fd, const uint8_t* buf, size_t len) {
    size_t off = 0;
    while (off < len && g_running.load()) {
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n > 0) {
            off += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            return false;
        }
    }
    return off == len;
}

bool read_all(int fd, uint8_t* buf, size_t len) {
    size_t off = 0;
    while (off < len && g_running.load()) {
        ssize_t n = recv(fd, buf + off, len - off, 0);
        if (n > 0) {
            off += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd{fd, POLLIN, 0};
            poll(&pfd, 1, 100);
            continue;
        } else {
            return false;
        }
    }
    return off == len;
}

// ============================================================================
// Linux uinput 10-point multi-touch device
// ============================================================================
class UinputTouch {
public:
    ~UinputTouch() { close_dev(); }

    bool init() {
        fd_ = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
        if (fd_ < 0) {
            perror("open /dev/uinput");
            return false;
        }

        if (ioctl(fd_, UI_SET_EVBIT, EV_KEY) < 0 ||
            ioctl(fd_, UI_SET_KEYBIT, BTN_TOUCH) < 0 ||
            ioctl(fd_, UI_SET_EVBIT, EV_ABS) < 0 ||
            ioctl(fd_, UI_SET_PROPBIT, INPUT_PROP_DIRECT) < 0) {
            perror("uinput set bits");
            close_dev();
            return false;
        }

        auto add_abs = [&](uint16_t code, int32_t min_v, int32_t max_v) -> bool {
            ioctl(fd_, UI_SET_ABSBIT, code);
            struct uinput_abs_setup setup{};
            setup.code = code;
            setup.absinfo.minimum = min_v;
            setup.absinfo.maximum = max_v;
            setup.absinfo.resolution = 0;
            return ioctl(fd_, UI_ABS_SETUP, &setup) >= 0;
        };

        if (!add_abs(ABS_X, 0, 65535) ||
            !add_abs(ABS_Y, 0, 65535) ||
            !add_abs(ABS_MT_SLOT, 0, 9) ||
            !add_abs(ABS_MT_TRACKING_ID, 0, 65535) ||
            !add_abs(ABS_MT_POSITION_X, 0, 65535) ||
            !add_abs(ABS_MT_POSITION_Y, 0, 65535) ||
            !add_abs(ABS_MT_PRESSURE, 0, 1024) ||
            !add_abs(ABS_MT_TOUCH_MAJOR, 0, 1024)) {
            perror("uinput abs setup");
            close_dev();
            return false;
        }

        struct uinput_setup usetup{};
        snprintf(usetup.name, UINPUT_MAX_NAME_SIZE, "USBLink Virtual Touchscreen");
        usetup.id.bustype = BUS_USB;
        usetup.id.vendor  = 0x18d1;
        usetup.id.product = 0x4ee7;
        usetup.id.version = 1;

        if (ioctl(fd_, UI_DEV_SETUP, &usetup) < 0 ||
            ioctl(fd_, UI_DEV_CREATE) < 0) {
            perror("uinput UI_DEV_CREATE");
            close_dev();
            return false;
        }
        return true;
    }

    struct Finger {
        uint8_t slot;
        uint16_t x;
        uint16_t y;
        uint16_t pressure;
        uint16_t major;
    };

    void inject(const std::vector<Finger>& fingers) {
        if (fd_ < 0) return;

        bool present[10] = {false};
        const Finger* incoming[10] = {nullptr};
        for (const auto& f : fingers) {
            if (f.slot < 10) {
                present[f.slot] = true;
                incoming[f.slot] = &f;
            }
        }

        std::vector<struct input_event> evs;
        evs.reserve(64);
        auto push_ev = [&](uint16_t type, uint16_t code, int32_t val) {
            struct input_event ev{};
            ev.type = type;
            ev.code = code;
            ev.value = val;
            evs.push_back(ev);
        };

        int active_before = 0;
        for (int s = 0; s < 10; ++s) {
            if (slots_[s].active) active_before++;
        }

        for (int s = 0; s < 10; ++s) {
            if (slots_[s].active && !present[s]) {
                push_ev(EV_ABS, ABS_MT_SLOT, s);
                push_ev(EV_ABS, ABS_MT_TRACKING_ID, -1);
                slots_[s].active = false;
            }
        }

        int first_active = -1;
        int active_after = 0;
        for (int s = 0; s < 10; ++s) {
            if (present[s]) {
                const Finger* f = incoming[s];
                push_ev(EV_ABS, ABS_MT_SLOT, s);
                if (!slots_[s].active) {
                    next_tid_ = (next_tid_ % 30000) + 1;
                    slots_[s].active = true;
                    slots_[s].tracking_id = next_tid_;
                    push_ev(EV_ABS, ABS_MT_TRACKING_ID, slots_[s].tracking_id);
                }
                push_ev(EV_ABS, ABS_MT_POSITION_X, f->x);
                push_ev(EV_ABS, ABS_MT_POSITION_Y, f->y);
                push_ev(EV_ABS, ABS_MT_PRESSURE, std::min<int32_t>(1024, f->pressure));
                push_ev(EV_ABS, ABS_MT_TOUCH_MAJOR, std::min<int32_t>(1024, f->major));
                slots_[s].x = f->x;
                slots_[s].y = f->y;
                if (first_active < 0) first_active = s;
                active_after++;
            }
        }

        if (active_before == 0 && active_after > 0) {
            push_ev(EV_KEY, BTN_TOUCH, 1);
        } else if (active_before > 0 && active_after == 0) {
            push_ev(EV_KEY, BTN_TOUCH, 0);
        }

        if (first_active >= 0) {
            push_ev(EV_ABS, ABS_X, slots_[first_active].x);
            push_ev(EV_ABS, ABS_Y, slots_[first_active].y);
        }

        if (!evs.empty()) {
            push_ev(EV_SYN, SYN_REPORT, 0);
            ssize_t unused = write(fd_, evs.data(), evs.size() * sizeof(struct input_event));
            (void)unused;
        }
    }

    void release_all() {
        inject({});
    }

    void close_dev() {
        if (fd_ >= 0) {
            release_all();
            ioctl(fd_, UI_DEV_DESTROY);
            close(fd_);
            fd_ = -1;
        }
    }

private:
    struct SlotState {
        bool active = false;
        int32_t tracking_id = 0;
        uint16_t x = 0;
        uint16_t y = 0;
    };
    int fd_ = -1;
    int32_t next_tid_ = 1;
    SlotState slots_[10]{};
};

// ============================================================================
// Wayland wlr-screencopy capture
// ============================================================================
struct OutputEntry {
    struct wl_output* wl_out = nullptr;
    uint32_t global_name = 0;
    std::string name;
    int32_t width = 0;
    int32_t height = 0;
};

struct ShmBuffer {
    struct wl_shm_pool* pool = nullptr;
    struct wl_buffer* buffer = nullptr;
    void* data = nullptr;
    size_t size = 0;
    int fd = -1;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride = 0;
    uint32_t format = 0;

    void destroy() {
        if (buffer) { wl_buffer_destroy(buffer); buffer = nullptr; }
        if (pool)   { wl_shm_pool_destroy(pool); pool = nullptr; }
        if (data && data != MAP_FAILED) { munmap(data, size); data = nullptr; }
        if (fd >= 0) { close(fd); fd = -1; }
        size = width = height = stride = format = 0;
    }

    bool ensure(struct wl_shm* shm, uint32_t w, uint32_t h, uint32_t st, uint32_t fmt) {
        size_t needed = static_cast<size_t>(st) * h;
        if (buffer && width == w && height == h && stride == st && format == fmt && size == needed) {
            return true;
        }
        destroy();
        fd = memfd_create("usblink-shm", MFD_CLOEXEC);
        if (fd < 0) return false;
        if (ftruncate(fd, static_cast<off_t>(needed)) < 0) {
            destroy();
            return false;
        }
        data = mmap(nullptr, needed, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (data == MAP_FAILED) {
            data = nullptr;
            destroy();
            return false;
        }
        pool = wl_shm_create_pool(shm, fd, static_cast<int32_t>(needed));
        buffer = wl_shm_pool_create_buffer(pool, 0,
                                           static_cast<int32_t>(w),
                                           static_cast<int32_t>(h),
                                           static_cast<int32_t>(st),
                                           fmt);
        size = needed;
        width = w;
        height = h;
        stride = st;
        format = fmt;
        return buffer != nullptr;
    }
};

class WaylandCapturer {
public:
    ~WaylandCapturer() { cleanup(); }

    bool init(const std::string& target_name) {
        display_ = wl_display_connect(nullptr);
        if (!display_) {
            fprintf(stderr, "Failed to connect to Wayland display\n");
            return false;
        }
        registry_ = wl_display_get_registry(display_);
        static const struct wl_registry_listener reg_listener = {
            on_global,
            on_global_remove
        };
        wl_registry_add_listener(registry_, &reg_listener, this);
        wl_display_roundtrip(display_);
        wl_display_roundtrip(display_);

        if (!shm_ || !sc_mgr_) {
            fprintf(stderr, "Missing wl_shm or zwlr_screencopy_manager_v1\n");
            return false;
        }

        for (auto* o : outputs_) {
            if (!target_name.empty() && o->name == target_name) {
                target_ = o;
                break;
            }
        }
        if (!target_ && !target_name.empty()) {
            fprintf(stderr, "Output '%s' not found. Available:", target_name.c_str());
            for (auto* o : outputs_) fprintf(stderr, " %s", o->name.c_str());
            fprintf(stderr, "\n");
            return false;
        }
        if (!target_ && !outputs_.empty()) {
            target_ = outputs_.front();
        }
        if (!target_) {
            fprintf(stderr, "No Wayland outputs found\n");
            return false;
        }
        fprintf(stderr, "[capture] bound output=%s (%dx%d) screencopy_v%u\n",
                target_->name.c_str(), target_->width, target_->height, sc_version_);
        return true;
    }

    struct CapturedFrame {
        const uint8_t* data = nullptr;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t stride = 0;
        uint32_t wl_format = 0;
        bool y_invert = false;
        uint64_t ready_ts_us = 0;
    };

    bool capture_frame(CapturedFrame& out) {
        frame_done_ = false;
        frame_failed_ = false;
        have_shm_info_ = false;
        copy_sent_ = false;
        flags_ = 0;
        cur_buf_ = &shm_bufs_[buf_idx_];

        struct zwlr_screencopy_frame_v1* frame =
            zwlr_screencopy_manager_v1_capture_output(sc_mgr_, 0, target_->wl_out);
        if (!frame) return false;

        static const struct zwlr_screencopy_frame_v1_listener frame_listener = {
            on_buffer,
            on_flags,
            on_ready,
            on_failed,
            on_damage,
            on_linux_dmabuf,
            on_buffer_done
        };
        zwlr_screencopy_frame_v1_add_listener(frame, &frame_listener, this);
        wl_display_flush(display_);

        while (!frame_done_ && !frame_failed_ && g_running.load()) {
            if (wl_display_dispatch(display_) < 0) {
                zwlr_screencopy_frame_v1_destroy(frame);
                return false;
            }
        }

        zwlr_screencopy_frame_v1_destroy(frame);
        if (frame_failed_ || !frame_done_ || !cur_buf_->data) {
            return false;
        }

        out.data = static_cast<const uint8_t*>(cur_buf_->data);
        out.width = cur_buf_->width;
        out.height = cur_buf_->height;
        out.stride = cur_buf_->stride;
        out.wl_format = cur_buf_->format;
        out.y_invert = (flags_ & ZWLR_SCREENCOPY_FRAME_V1_FLAGS_Y_INVERT) != 0;
        out.ready_ts_us = ready_ts_us_;
        buf_idx_ ^= 1;
        return true;
    }

    void cleanup() {
        shm_bufs_[0].destroy();
        shm_bufs_[1].destroy();
        for (auto* o : outputs_) {
            if (o->wl_out) wl_output_destroy(o->wl_out);
            delete o;
        }
        outputs_.clear();
        if (sc_mgr_) { zwlr_screencopy_manager_v1_destroy(sc_mgr_); sc_mgr_ = nullptr; }
        if (shm_) { wl_shm_destroy(shm_); shm_ = nullptr; }
        if (registry_) { wl_registry_destroy(registry_); registry_ = nullptr; }
        if (display_) { wl_display_disconnect(display_); display_ = nullptr; }
    }

private:
    static bool is_preferred_shm(uint32_t fmt) {
        return fmt == WL_SHM_FORMAT_XRGB8888 ||
               fmt == WL_SHM_FORMAT_ARGB8888 ||
               fmt == WL_SHM_FORMAT_XBGR8888 ||
               fmt == WL_SHM_FORMAT_ABGR8888;
    }

    static void on_global(void* data, struct wl_registry* reg, uint32_t name,
                          const char* iface, uint32_t version) {
        auto* self = static_cast<WaylandCapturer*>(data);
        if (strcmp(iface, wl_shm_interface.name) == 0) {
            self->shm_ = static_cast<struct wl_shm*>(
                wl_registry_bind(reg, name, &wl_shm_interface, 1));
        } else if (strcmp(iface, zwlr_screencopy_manager_v1_interface.name) == 0) {
            self->sc_version_ = std::min<uint32_t>(version, 3);
            self->sc_mgr_ = static_cast<struct zwlr_screencopy_manager_v1*>(
                wl_registry_bind(reg, name, &zwlr_screencopy_manager_v1_interface, self->sc_version_));
        } else if (strcmp(iface, wl_output_interface.name) == 0) {
            auto* entry = new OutputEntry();
            entry->global_name = name;
            uint32_t bind_v = std::min<uint32_t>(version, 4);
            entry->wl_out = static_cast<struct wl_output*>(
                wl_registry_bind(reg, name, &wl_output_interface, bind_v));
            static const struct wl_output_listener out_listener = {
                on_out_geometry,
                on_out_mode,
                on_out_done,
                on_out_scale,
                on_out_name,
                on_out_description
            };
            wl_output_add_listener(entry->wl_out, &out_listener, entry);
            self->outputs_.push_back(entry);
        }
    }

    static void on_global_remove(void*, struct wl_registry*, uint32_t) {}
    static void on_out_geometry(void*, struct wl_output*, int32_t, int32_t,
                                int32_t, int32_t, int32_t, const char*,
                                const char*, int32_t) {}
    static void on_out_mode(void* data, struct wl_output*, uint32_t flags,
                            int32_t w, int32_t h, int32_t) {
        if (flags & WL_OUTPUT_MODE_CURRENT) {
            auto* e = static_cast<OutputEntry*>(data);
            e->width = w;
            e->height = h;
        }
    }
    static void on_out_done(void*, struct wl_output*) {}
    static void on_out_scale(void*, struct wl_output*, int32_t) {}
    static void on_out_name(void* data, struct wl_output*, const char* name) {
        static_cast<OutputEntry*>(data)->name = name ? name : "";
    }
    static void on_out_description(void*, struct wl_output*, const char*) {}

    void trigger_copy(struct zwlr_screencopy_frame_v1* frame) {
        if (copy_sent_ || !have_shm_info_) return;
        if (!cur_buf_->ensure(shm_, pend_w_, pend_h_, pend_stride_, pend_fmt_)) {
            frame_failed_ = true;
            return;
        }
        copy_sent_ = true;
        zwlr_screencopy_frame_v1_copy(frame, cur_buf_->buffer);
        wl_display_flush(display_);
    }

    static void on_buffer(void* data, struct zwlr_screencopy_frame_v1* frame,
                          uint32_t format, uint32_t w, uint32_t h, uint32_t stride) {
        auto* self = static_cast<WaylandCapturer*>(data);
        if (!self->have_shm_info_ || (!is_preferred_shm(self->pend_fmt_) && is_preferred_shm(format))) {
            self->pend_fmt_ = format;
            self->pend_w_ = w;
            self->pend_h_ = h;
            self->pend_stride_ = stride;
            self->have_shm_info_ = true;
        }
        if (self->sc_version_ < 3) {
            self->trigger_copy(frame);
        }
    }

    static void on_flags(void* data, struct zwlr_screencopy_frame_v1*, uint32_t flags) {
        static_cast<WaylandCapturer*>(data)->flags_ = flags;
    }

    static void on_ready(void* data, struct zwlr_screencopy_frame_v1*,
                         uint32_t, uint32_t, uint32_t) {
        auto* self = static_cast<WaylandCapturer*>(data);
        self->ready_ts_us_ = now_us();
        self->frame_done_ = true;
    }

    static void on_failed(void* data, struct zwlr_screencopy_frame_v1*) {
        static_cast<WaylandCapturer*>(data)->frame_failed_ = true;
    }

    static void on_damage(void*, struct zwlr_screencopy_frame_v1*,
                          uint32_t, uint32_t, uint32_t, uint32_t) {}
    static void on_linux_dmabuf(void*, struct zwlr_screencopy_frame_v1*,
                                uint32_t, uint32_t, uint32_t) {}
    static void on_buffer_done(void* data, struct zwlr_screencopy_frame_v1* frame) {
        static_cast<WaylandCapturer*>(data)->trigger_copy(frame);
    }

    struct wl_display* display_ = nullptr;
    struct wl_registry* registry_ = nullptr;
    struct wl_shm* shm_ = nullptr;
    struct zwlr_screencopy_manager_v1* sc_mgr_ = nullptr;
    uint32_t sc_version_ = 1;
    std::vector<OutputEntry*> outputs_;
    OutputEntry* target_ = nullptr;

    ShmBuffer shm_bufs_[2]{};
    int buf_idx_ = 0;
    ShmBuffer* cur_buf_ = nullptr;

    uint32_t pend_fmt_ = 0, pend_w_ = 0, pend_h_ = 0, pend_stride_ = 0;
    bool have_shm_info_ = false;
    bool copy_sent_ = false;
    bool frame_done_ = false;
    bool frame_failed_ = false;
    uint32_t flags_ = 0;
    uint64_t ready_ts_us_ = 0;
};

// ============================================================================
// Low-Latency H.264 NVENC Encoder
// ============================================================================
class NvencEncoder {
public:
    ~NvencEncoder() { close_enc(); }

    bool init(uint32_t src_w, uint32_t src_h, int max_h, int fps, int64_t bitrate,
              uint32_t wl_format, bool use_hevc) {
        close_enc();
        src_w_ = src_w;
        src_h_ = src_h;
        uint32_t w = src_w, h = src_h;
        if (max_h > 0 && src_h > static_cast<uint32_t>(max_h)) {
            h = static_cast<uint32_t>(max_h) & ~1u;
            w = static_cast<uint32_t>((static_cast<uint64_t>(src_w) * h / src_h)) & ~1u;
        }
        width_ = w;
        height_ = h;
        fps_ = fps;
        use_hevc_ = use_hevc;

        AVPixelFormat src_fmt = map_wl_format(wl_format);
        if (src_fmt == AV_PIX_FMT_NONE) {
            fprintf(stderr, "Unsupported wl_shm format 0x%x\n", wl_format);
            return false;
        }
        src_fmt_ = src_fmt;

        const char* enc_name = use_hevc_ ? "hevc_nvenc" : "h264_nvenc";
        const AVCodec* codec = avcodec_find_encoder_by_name(enc_name);
        if (!codec) {
            fprintf(stderr, "%s encoder not found\n", enc_name);
            return false;
        }

        // Try direct RGB->NVENC zero-CPU conversion first; fallback to sws->NV12
        const bool scaling = (w != src_w || h != src_h);
        AVPixelFormat enc_pix_fmt = (!scaling && (src_fmt == AV_PIX_FMT_BGR0 || src_fmt == AV_PIX_FMT_RGB0))
                                        ? src_fmt
                                        : AV_PIX_FMT_NV12;
        if (!open_codec(codec, enc_pix_fmt, w, h, fps, bitrate)) {
            if (enc_pix_fmt != AV_PIX_FMT_NV12) {
                fprintf(stderr, "[nvenc] direct %d open failed, falling back to NV12\n", enc_pix_fmt);
                enc_pix_fmt = AV_PIX_FMT_NV12;
                if (!open_codec(codec, enc_pix_fmt, w, h, fps, bitrate)) {
                    return false;
                }
            } else {
                return false;
            }
        }
        enc_fmt_ = enc_pix_fmt;

        frame_ = av_frame_alloc();
        frame_->format = enc_fmt_;
        frame_->width = static_cast<int>(w);
        frame_->height = static_cast<int>(h);
        if (av_frame_get_buffer(frame_, 32) < 0) {
            close_enc();
            return false;
        }

        if (src_fmt_ != enc_fmt_ || scaling) {
            sws_ = sws_alloc_context();
            if (sws_) {
                av_opt_set_int(sws_, "srcw", src_w, 0);
                av_opt_set_int(sws_, "srch", src_h, 0);
                av_opt_set_int(sws_, "src_format", src_fmt_, 0);
                av_opt_set_int(sws_, "dstw", w, 0);
                av_opt_set_int(sws_, "dsth", h, 0);
                av_opt_set_int(sws_, "dst_format", enc_fmt_, 0);
                av_opt_set_int(sws_, "sws_flags", scaling ? SWS_FAST_BILINEAR : SWS_POINT, 0);
                av_opt_set_int(sws_, "threads", 6, 0);
                if (sws_init_context(sws_, nullptr, nullptr) < 0) { sws_freeContext(sws_); sws_ = nullptr; }
            }
            if (!sws_) {
                close_enc();
                return false;
            }
        }

        pkt_ = av_packet_alloc();
        pts_ = 0;
        fprintf(stderr, "[nvenc] initialized %s %ux%u (src %ux%u) @%dfps bitrate=%ldM src_fmt=%d enc_fmt=%d\n",
                enc_name, w, h, src_w, src_h, fps, bitrate / 1000000L, src_fmt_, enc_fmt_);
        return true;
    }

    bool encode(const WaylandCapturer::CapturedFrame& cap, bool force_idr,
                std::vector<uint8_t>& out_nal) {
        if (av_frame_make_writable(frame_) < 0) return false;

        if (sws_) {
            const uint8_t* src_slices[1];
            int src_strides[1];
            if (cap.y_invert) {
                src_slices[0] = cap.data + static_cast<size_t>(cap.height - 1) * cap.stride;
                src_strides[0] = -static_cast<int>(cap.stride);
            } else {
                src_slices[0] = cap.data;
                src_strides[0] = static_cast<int>(cap.stride);
            }
            sws_scale(sws_, src_slices, src_strides, 0, static_cast<int>(cap.height),
                      frame_->data, frame_->linesize);
        } else {
            const uint32_t row_bytes = cap.width * 4;
            uint8_t* dst = frame_->data[0];
            for (uint32_t y = 0; y < cap.height; ++y) {
                uint32_t sy = cap.y_invert ? (cap.height - 1 - y) : y;
                memcpy(dst + static_cast<size_t>(y) * frame_->linesize[0],
                       cap.data + static_cast<size_t>(sy) * cap.stride,
                       row_bytes);
            }
        }

        frame_->pts = pts_++;
        frame_->pict_type = force_idr ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;

        int ret = avcodec_send_frame(ctx_, frame_);
        if (ret < 0) return false;

        out_nal.clear();
        while (true) {
            ret = avcodec_receive_packet(ctx_, pkt_);
            if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
            if (ret < 0) return false;
            out_nal.insert(out_nal.end(), pkt_->data, pkt_->data + pkt_->size);
            av_packet_unref(pkt_);
        }
        return !out_nal.empty();
    }

    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    uint32_t src_width() const { return src_w_; }
    uint32_t src_height() const { return src_h_; }
    AVPixelFormat src_fmt() const { return src_fmt_; }
    bool use_hevc() const { return use_hevc_; }

    static AVPixelFormat map_wl_format(uint32_t wl_fmt) {
        switch (wl_fmt) {
            case WL_SHM_FORMAT_XRGB8888:
            case WL_SHM_FORMAT_ARGB8888:
                return AV_PIX_FMT_BGR0;
            case WL_SHM_FORMAT_XBGR8888:
            case WL_SHM_FORMAT_ABGR8888:
                return AV_PIX_FMT_RGB0;
            default:
                return AV_PIX_FMT_NONE;
        }
    }

    void close_enc() {
        if (pkt_) { av_packet_free(&pkt_); }
        if (frame_) { av_frame_free(&frame_); }
        if (sws_) { sws_freeContext(sws_); sws_ = nullptr; }
        if (ctx_) { avcodec_free_context(&ctx_); }
    }

private:
    bool open_codec(const AVCodec* codec, AVPixelFormat pix_fmt,
                    uint32_t w, uint32_t h, int fps, int64_t bitrate) {
        ctx_ = avcodec_alloc_context3(codec);
        if (!ctx_) return false;
        ctx_->width = static_cast<int>(w);
        ctx_->height = static_cast<int>(h);
        ctx_->pix_fmt = pix_fmt;
        ctx_->time_base = AVRational{1, fps};
        ctx_->framerate = AVRational{fps, 1};
        ctx_->bit_rate = bitrate;
        ctx_->rc_max_rate = bitrate;
        ctx_->rc_buffer_size = static_cast<int>(bitrate / 30);
        ctx_->gop_size = fps * 2;
        ctx_->max_b_frames = 0;
        ctx_->flags |= AV_CODEC_FLAG_LOW_DELAY;

        av_opt_set(ctx_->priv_data, "preset", "p1", 0);
        av_opt_set(ctx_->priv_data, "tune", "ull", 0);
        av_opt_set(ctx_->priv_data, "zerolatency", "1", 0);
        av_opt_set(ctx_->priv_data, "delay", "0", 0);
        av_opt_set(ctx_->priv_data, "rc", "cbr", 0);
        av_opt_set(ctx_->priv_data, "rc-lookahead", "0", 0);
        av_opt_set(ctx_->priv_data, "spatial-aq", "0", 0);
        av_opt_set(ctx_->priv_data, "temporal-aq", "0", 0);
        av_opt_set(ctx_->priv_data, "aud", "0", 0);
        av_opt_set(ctx_->priv_data, "forced-idr", "1", 0);
        if (pix_fmt == AV_PIX_FMT_BGR0 || pix_fmt == AV_PIX_FMT_RGB0) {
            av_opt_set(ctx_->priv_data, "rgb_mode", "yuv420", 0);
        }

        if (avcodec_open2(ctx_, codec, nullptr) < 0) {
            avcodec_free_context(&ctx_);
            return false;
        }
        return true;
    }

    AVCodecContext* ctx_ = nullptr;
    AVFrame* frame_ = nullptr;
    AVPacket* pkt_ = nullptr;
    SwsContext* sws_ = nullptr;
    uint32_t width_ = 0, height_ = 0;
    uint32_t src_w_ = 0, src_h_ = 0;
    int fps_ = 90;
    int64_t pts_ = 0;
    AVPixelFormat src_fmt_ = AV_PIX_FMT_NONE;
    AVPixelFormat enc_fmt_ = AV_PIX_FMT_NONE;
    bool use_hevc_ = false;
};

// ============================================================================
// Telemetry & Socket Session
// ============================================================================
struct Telemetry {
    std::mutex mu;
    uint64_t usb_rtt_us = 2000;
    std::vector<uint32_t> enc_samples;
    std::vector<uint32_t> dec_samples;
    std::vector<uint32_t> usb1way_samples;
    std::vector<uint32_t> pipe_samples;
    uint64_t frames_sent = 0;
    uint64_t bytes_sent = 0;
    uint64_t acks_recv = 0;

    static double pct(std::vector<uint32_t> v, double q) {
        if (v.empty()) return 0.0;
        std::sort(v.begin(), v.end());
        size_t idx = static_cast<size_t>(q * (v.size() - 1));
        return static_cast<double>(v[idx]) / 1000.0;
    }
    static double avg(const std::vector<uint32_t>& v) {
        if (v.empty()) return 0.0;
        uint64_t sum = 0;
        for (uint32_t x : v) sum += x;
        return static_cast<double>(sum) / (v.size() * 1000.0);
    }
};

int connect_adb_port(int port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

void tune_socket(int fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int buf = 131072;
    setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf));
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &buf, sizeof(buf));
    // Never block forever on a dead USB link: a send stuck > 3 s ends the session.
    struct timeval tv{3, 0};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
}

} // namespace

int main(int argc, char** argv) {
    std::string output_name;
    std::string codec_name = "hevc";
    int port = 27183;
    int sock_fd_arg = -1;
    int fps = 90;
    int max_height = 0;
    int64_t bitrate = 12000000;
    int benchmark_sec = 0;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--output" && i + 1 < argc) output_name = argv[++i];
        else if (a == "--codec" && i + 1 < argc) codec_name = argv[++i];
        else if (a == "--port" && i + 1 < argc) port = atoi(argv[++i]);
        else if (a == "--fd" && i + 1 < argc) sock_fd_arg = atoi(argv[++i]);
        else if (a == "--fps" && i + 1 < argc) fps = atoi(argv[++i]);
        else if (a == "--max-height" && i + 1 < argc) max_height = atoi(argv[++i]);
        else if (a == "--bitrate" && i + 1 < argc) bitrate = atoll(argv[++i]);
        else if (a == "--benchmark" && i + 1 < argc) benchmark_sec = atoi(argv[++i]);
        else {
            fprintf(stderr, "Usage: %s [--output NAME] [--codec h264|hevc] [--fd N | --port 27183] "
                            "[--fps 90] [--max-height H] [--bitrate 12000000] [--benchmark SEC]\n", argv[0]);
            return EXIT_SETUP;
        }
    }
    const bool use_hevc = (codec_name == "hevc" || codec_name == "h265");
    fps = std::max(1, std::min(fps, 240));

    signal(SIGINT, handle_sig);
    signal(SIGTERM, handle_sig);
    signal(SIGPIPE, SIG_IGN);

    UinputTouch touch;
    if (!touch.init()) return EXIT_SETUP;

    WaylandCapturer cap;
    if (!cap.init(output_name)) return EXIT_CAPTURE;

    int sock = -1;
    if (sock_fd_arg >= 0) {
        sock = sock_fd_arg;
    } else {
        for (int retry = 0; retry < 50 && g_running.load(); ++retry) {
            sock = connect_adb_port(port);
            if (sock >= 0) break;
            usleep(100000);
        }
    }
    if (sock < 0) {
        fprintf(stderr, "No phone connection (fd/port %d)\n", port);
        return EXIT_DISCONNECT;
    }
    tune_socket(sock);
    fprintf(stderr, "[usb] session socket ready (fd=%d)\n", sock);

    std::atomic<bool> session_alive{true};
    std::atomic<uint64_t> touch_packets{0};
    std::atomic<uint64_t> last_rx_us{now_us()};
    std::mutex write_mu;
    Telemetry telem;

    std::thread reader_thr([&]() {
        uint8_t hdr[16];
        while (g_running.load() && session_alive.load()) {
            uint8_t msg_type = 0;
            if (!read_all(sock, &msg_type, 1)) break;
            last_rx_us.store(now_us());

            if (msg_type == MSG_TOUCH_FRAME) {
                uint8_t count = 0;
                if (!read_all(sock, &count, 1)) break;
                if (count > 10) { fprintf(stderr, "[usb] bad touch count %u\n", count); break; }
                std::vector<UinputTouch::Finger> fingers;
                if (count > 0) {
                    uint8_t payload[90];
                    if (!read_all(sock, payload, static_cast<size_t>(count) * 9)) break;
                    fingers.reserve(count);
                    for (uint8_t i = 0; i < count; ++i) {
                        const uint8_t* p = payload + i * 9;
                        UinputTouch::Finger f{};
                        f.slot = p[0];
                        f.x = get_u16(p + 1);
                        f.y = get_u16(p + 3);
                        f.pressure = get_u16(p + 5);
                        f.major = get_u16(p + 7);
                        fingers.push_back(f);
                    }
                }
                ++touch_packets;
                touch.inject(fingers);
            } else if (msg_type == MSG_FRAME_ACK) {
                if (!read_all(sock, hdr, 12)) break;
                uint64_t cap_ts = get_u64(hdr);
                uint32_t dec_us = get_u32(hdr + 8);
                uint64_t ack_now = now_us();
                if (ack_now > cap_ts) {
                    uint64_t rtt_total = ack_now - cap_ts;
                    std::lock_guard<std::mutex> lk(telem.mu);
                    uint64_t one_way_ret = telem.usb_rtt_us / 2;
                    uint64_t pipe_us = (rtt_total > one_way_ret) ? (rtt_total - one_way_ret) : rtt_total;
                    if (pipe_us < 250000) {
                        if (telem.dec_samples.size() > 4000) telem.dec_samples.erase(telem.dec_samples.begin(), telem.dec_samples.begin() + 2000);
                        if (telem.pipe_samples.size() > 4000) telem.pipe_samples.erase(telem.pipe_samples.begin(), telem.pipe_samples.begin() + 2000);
                        telem.dec_samples.push_back(dec_us);
                        telem.pipe_samples.push_back(static_cast<uint32_t>(pipe_us));
                    }
                    telem.acks_recv++;
                }
            } else if (msg_type == MSG_PONG) {
                if (!read_all(sock, hdr, 8)) break;
                uint64_t ping_ts = get_u64(hdr);
                uint64_t pong_now = now_us();
                if (pong_now > ping_ts) {
                    uint64_t rtt = pong_now - ping_ts;
                    std::lock_guard<std::mutex> lk(telem.mu);
                    telem.usb_rtt_us = (telem.usb_rtt_us * 3 + rtt) / 4;
                    if (telem.usb1way_samples.size() > 4000) telem.usb1way_samples.erase(telem.usb1way_samples.begin(), telem.usb1way_samples.begin() + 2000);
                    telem.usb1way_samples.push_back(static_cast<uint32_t>(rtt / 2));
                }
            } else if (msg_type == MSG_REQUEST_IDR) {
                g_want_idr.store(true);
            } else if (msg_type == MSG_START) {
                if (!read_all(sock, hdr, 1)) break;   // already streaming: ignore
            } else if (msg_type == MSG_HELLO) {
                if (!read_all(sock, hdr, 8)) break;   // late hello: ignore
            } else {
                fprintf(stderr, "[usb] unknown msg_type=0x%02x\n", msg_type);
                break;
            }
        }
        session_alive.store(false);
    });

    std::thread ping_thr([&]() {
        while (g_running.load() && session_alive.load()) {
            uint8_t buf[9];
            buf[0] = MSG_PING;
            put_u64(buf + 1, now_us());
            {
                std::lock_guard<std::mutex> lk(write_mu);
                if (!write_all(sock, buf, sizeof(buf))) {
                    session_alive.store(false);
                    break;
                }
            }
            // Phone silent for > 4 s (not even a pong) means the link is dead.
            if (now_us() - last_rx_us.load() > 4000000ULL) {
                fprintf(stderr, "[usb] phone silent for 4 s, ending session\n");
                session_alive.store(false);
                shutdown(sock, SHUT_RDWR);
                break;
            }
            for (int i = 0; i < 5 && session_alive.load() && g_running.load(); ++i) usleep(50000);
        }
    });

    NvencEncoder enc;
    bool enc_ready = false;
    std::vector<uint8_t> nal;
    std::vector<uint8_t> tx_buf;
    int exit_code = EXIT_DISCONNECT;

    const uint64_t start_ts = now_us();
    uint64_t last_stat_ts = start_ts;
    uint64_t last_ok_capture = start_ts;
    uint64_t interval_frames = 0;
    uint64_t interval_bytes = 0;
    const uint64_t frame_period_us = 1000000ULL / static_cast<uint64_t>(fps);

    while (g_running.load() && session_alive.load()) {
        uint64_t loop_t0 = now_us();
        if (benchmark_sec > 0 && (loop_t0 - start_ts) >= static_cast<uint64_t>(benchmark_sec) * 1000000ULL) {
            exit_code = EXIT_OK;
            break;
        }

        WaylandCapturer::CapturedFrame cap_frame{};
        if (!cap.capture_frame(cap_frame)) {
            if (!g_running.load()) break;
            if (loop_t0 - last_ok_capture > 3000000ULL) {
                fprintf(stderr, "[capture] no frame for 3 s (output gone?)\n");
                exit_code = EXIT_CAPTURE;
                break;
            }
            usleep(5000);
            continue;
        }
        last_ok_capture = now_us();

        bool need_idr = g_want_idr.exchange(false);
        if (!enc_ready ||
            cap_frame.width != enc.src_width() ||
            cap_frame.height != enc.src_height() ||
            NvencEncoder::map_wl_format(cap_frame.wl_format) != enc.src_fmt()) {
            if (!enc.init(cap_frame.width, cap_frame.height, max_height, fps, bitrate,
                          cap_frame.wl_format, use_hevc)) {
                exit_code = EXIT_SETUP;
                break;
            }
            uint8_t cfg[8];
            cfg[0] = MSG_VIDEO_CONFIG;
            put_u16(cfg + 1, static_cast<uint16_t>(enc.width()));
            put_u16(cfg + 3, static_cast<uint16_t>(enc.height()));
            put_u16(cfg + 5, static_cast<uint16_t>(fps));
            cfg[7] = use_hevc ? 1 : 0;
            {
                std::lock_guard<std::mutex> lk(write_mu);
                if (!write_all(sock, cfg, sizeof(cfg))) break;
            }
            enc_ready = true;
            need_idr = true;
        }

        uint64_t enc_t0 = now_us();
        if (!enc.encode(cap_frame, need_idr, nal)) {
            if (need_idr) g_want_idr.store(true);
            continue;
        }
        uint32_t enc_us = static_cast<uint32_t>(now_us() - enc_t0);

        tx_buf.resize(17 + nal.size());
        tx_buf[0] = MSG_VIDEO_FRAME;
        put_u64(tx_buf.data() + 1, cap_frame.ready_ts_us);
        put_u32(tx_buf.data() + 9, enc_us);
        put_u32(tx_buf.data() + 13, static_cast<uint32_t>(nal.size()));
        memcpy(tx_buf.data() + 17, nal.data(), nal.size());

        {
            std::lock_guard<std::mutex> lk(write_mu);
            if (!write_all(sock, tx_buf.data(), tx_buf.size())) {
                session_alive.store(false);
                break;
            }
        }

        {
            std::lock_guard<std::mutex> lk(telem.mu);
            if (telem.enc_samples.size() > 4000) telem.enc_samples.erase(telem.enc_samples.begin(), telem.enc_samples.begin() + 2000);
            telem.enc_samples.push_back(enc_us);
            telem.frames_sent++;
            telem.bytes_sent += nal.size();
        }
        interval_frames++;
        interval_bytes += nal.size();

        uint64_t now = now_us();
        if (now - last_stat_ts >= 5000000ULL) {
            std::lock_guard<std::mutex> lk(telem.mu);
            double dt = static_cast<double>(now - last_stat_ts) / 1000000.0;
            fprintf(stderr,
                    "[stat] fps=%.1f mbps=%.2f enc_avg=%.2fms usb_1way=%.2fms dec_avg=%.2fms pipeline_avg=%.2fms touches=%lu\n",
                    interval_frames / dt, (interval_bytes * 8.0) / (dt * 1000000.0),
                    Telemetry::avg(telem.enc_samples),
                    static_cast<double>(telem.usb_rtt_us) / 2000.0,
                    Telemetry::avg(telem.dec_samples),
                    Telemetry::avg(telem.pipe_samples),
                    static_cast<unsigned long>(touch_packets.load()));
            last_stat_ts = now;
            interval_frames = 0;
            interval_bytes = 0;
        }

        uint64_t spent = now - loop_t0;
        if (spent < frame_period_us) {
            usleep(static_cast<useconds_t>(frame_period_us - spent));
        }
    }
    if (!g_running.load() && exit_code == EXIT_DISCONNECT) exit_code = EXIT_OK;

    session_alive.store(false);
    g_running.store(false);
    shutdown(sock, SHUT_RDWR);
    if (reader_thr.joinable()) reader_thr.join();
    if (ping_thr.joinable()) ping_thr.join();
    close(sock);

    {
        std::lock_guard<std::mutex> lk(telem.mu);
        double elapsed = static_cast<double>(now_us() - start_ts) / 1000000.0;
        fprintf(stdout,
                "BENCH_SUMMARY frames=%lu acks=%lu duration_s=%.2f avg_fps=%.1f "
                "enc_avg_ms=%.2f enc_p95_ms=%.2f usb_1way_avg_ms=%.2f "
                "dec_avg_ms=%.2f dec_p95_ms=%.2f pipeline_avg_ms=%.2f pipeline_p50_ms=%.2f pipeline_p95_ms=%.2f\n",
                static_cast<unsigned long>(telem.frames_sent),
                static_cast<unsigned long>(telem.acks_recv),
                elapsed, elapsed > 0 ? telem.frames_sent / elapsed : 0.0,
                Telemetry::avg(telem.enc_samples), Telemetry::pct(telem.enc_samples, 0.95),
                Telemetry::avg(telem.usb1way_samples),
                Telemetry::avg(telem.dec_samples), Telemetry::pct(telem.dec_samples, 0.95),
                Telemetry::avg(telem.pipe_samples), Telemetry::pct(telem.pipe_samples, 0.50),
                Telemetry::pct(telem.pipe_samples, 0.95));
        fflush(stdout);
    }

    touch.close_dev();
    fprintf(stderr, "[exit] code=%d\n", exit_code);
    return exit_code;
}
