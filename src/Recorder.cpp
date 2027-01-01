#include <Geode/Geode.hpp>
#include <Geode/utils/string.hpp>
#include <GLES2/gl2.h>
#include <EGL/egl.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaMuxer.h>
#include <fcntl.h>
#include <unistd.h>
#include <ctime>
#include "Recorder.hpp"

using namespace geode::prelude;

static void notify(std::string const& text, bool ok) {
    Loader::get()->queueInMainThread([=] {
        Notification::create(text, ok ? NotificationIcon::Success : NotificationIcon::Error, 4.f)->show();
    });
}

Recorder& Recorder::get() {
    static auto* instance = new Recorder; // sengaja tidak dihancurkan saat keluar
    return *instance;
}

bool Recorder::start(std::string& message) {
    if (m_busy) { message = "Video sebelumnya masih diproses."; return false; }
    if (m_thread.joinable()) m_thread.join();

    auto surface = eglGetCurrentSurface(EGL_DRAW);
    auto display = eglGetCurrentDisplay();
    EGLint sw = 0, sh = 0;
    eglQuerySurface(display, surface, EGL_WIDTH, &sw);
    eglQuerySurface(display, surface, EGL_HEIGHT, &sh);
    if (sw <= 0 || sh <= 0) { message = "Ukuran layar tidak terbaca."; return false; }

    auto mod = Mod::get();
    int target = mod->getSettingValue<int64_t>("height");
    m_fps = mod->getSettingValue<int64_t>("fps");
    int bitrate = mod->getSettingValue<int64_t>("bitrate") * 1000000;
    char const* mime = mod->getSettingValue<bool>("hevc") ? "video/hevc" : "video/avc";
    m_h = target / 16 * 16;
    m_w = static_cast<int>(static_cast<int64_t>(m_h) * sw / sh) / 16 * 16;

    m_codec = AMediaCodec_createEncoderByType(mime);
    if (!m_codec) { message = "Encoder tidak tersedia di HP ini."; return false; }
    auto format = AMediaFormat_new();
    AMediaFormat_setString(format, "mime", mime);
    AMediaFormat_setInt32(format, "width", m_w);
    AMediaFormat_setInt32(format, "height", m_h);
    AMediaFormat_setInt32(format, "color-format", 21); // NV12
    AMediaFormat_setInt32(format, "bitrate", bitrate);
    AMediaFormat_setInt32(format, "frame-rate", m_fps);
    AMediaFormat_setInt32(format, "i-frame-interval", 1);
    auto result = AMediaCodec_configure(m_codec, format, nullptr, nullptr, AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
    AMediaFormat_delete(format);
    if (result != AMEDIA_OK || AMediaCodec_start(m_codec) != AMEDIA_OK) {
        release();
        message = fmt::format("HP menolak {}x{} @{}fps. Turunkan pengaturan.", m_w, m_h, m_fps);
        return false;
    }

    m_path = utils::string::pathToString(mod->getSaveDir() / fmt::format("render-{}.mp4", std::time(nullptr)));
    m_fd = open(m_path.c_str(), O_CREAT | O_TRUNC | O_RDWR, 0644);
    if (m_fd >= 0) m_muxer = AMediaMuxer_new(m_fd, AMEDIAMUXER_OUTPUT_FORMAT_MPEG_4);
    if (!m_muxer) { release(); message = "File video tidak bisa dibuat."; return false; }

    m_track = -1; m_lastPts = 0; m_frames = 0; m_dropped = 0; m_failed = false;
    m_paused = false; m_pausedTotal = {};
    m_start = m_next = Clock::now();
    m_busy = true; m_recording = true;
    m_thread = std::thread(&Recorder::encodeLoop, this);
    message = fmt::format("Merekam {}x{} ({})", m_w, m_h, m_h > sh ? "upscale" : "dari layar");
    return true;
}

void Recorder::stop() {
    { std::lock_guard lock(m_mutex); m_recording = false; }
    m_cv.notify_one();
}

void Recorder::togglePause() {
    if (!m_recording) return;
    if (m_paused) { m_pausedTotal += Clock::now() - m_pauseStart; m_next = Clock::now(); }
    else m_pauseStart = Clock::now();
    m_paused = !m_paused;
}

void Recorder::capture(int width, int height) {
    if (!m_recording || m_paused) return;
    auto now = Clock::now();
    if (now < m_next) return;
    auto step = std::chrono::nanoseconds(1000000000 / m_fps);
    m_next += step;
    if (m_next < now) m_next = now + step;

    Frame frame{{}, width, height, std::chrono::duration_cast<std::chrono::microseconds>(now - m_start - m_pausedTotal).count()};
    {
        std::lock_guard lock(m_mutex);
        if (m_queue.size() >= 4) { ++m_dropped; return; } // gameplay diutamakan
        if (!m_free.empty()) { frame.rgba = std::move(m_free.back()); m_free.pop_back(); }
    }
    frame.rgba.resize(static_cast<size_t>(width) * height * 4);
    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, frame.rgba.data());
    {
        std::lock_guard lock(m_mutex);
        m_queue.push_back(std::move(frame));
    }
    m_cv.notify_one();
}

// RGBA (terbalik dari OpenGL) -> NV12, sekaligus scaling
void Recorder::convert(Frame const& f, uint8_t* out) {
    uint8_t* uv = out + m_w * m_h;
    for (int y = 0; y < m_h; ++y) {
        int sy = f.h - 1 - static_cast<int>(static_cast<int64_t>(y) * f.h / m_h);
        uint8_t const* row = f.rgba.data() + static_cast<size_t>(sy) * f.w * 4;
        for (int x = 0; x < m_w; ++x) {
            uint8_t const* p = row + static_cast<int64_t>(x) * f.w / m_w * 4;
            int r = p[0], g = p[1], b = p[2];
            *out++ = ((66 * r + 129 * g + 25 * b + 128) >> 8) + 16;
            if (!(y & 1) && !(x & 1)) {
                *uv++ = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
                *uv++ = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
            }
        }
    }
}

void Recorder::drain(bool end) {
    AMediaCodecBufferInfo info;
    auto deadline = Clock::now() + std::chrono::seconds(5);
    while (Clock::now() < deadline) {
        auto i = AMediaCodec_dequeueOutputBuffer(m_codec, &info, end ? 10000 : 0);
        if (i == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            auto format = AMediaCodec_getOutputFormat(m_codec);
            m_track = AMediaMuxer_addTrack(m_muxer, format);
            AMediaFormat_delete(format);
            if (m_track < 0 || AMediaMuxer_start(m_muxer) != AMEDIA_OK) m_failed = true;
        } else if (i >= 0) {
            size_t size = 0;
            auto data = AMediaCodec_getOutputBuffer(m_codec, i, &size);
            bool config = info.flags & 2; // codec config
            if (data && info.size > 0 && !config && m_track >= 0 && !m_failed) {
                if (AMediaMuxer_writeSampleData(m_muxer, m_track, data, &info) != AMEDIA_OK) m_failed = true;
                else ++m_frames;
            }
            AMediaCodec_releaseOutputBuffer(m_codec, i, false);
            if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) return;
        } else if (i == AMEDIACODEC_INFO_TRY_AGAIN_LATER && !end) return;
    }
    if (end) m_failed = true;
}

void Recorder::encodeLoop() {
    while (true) {
        Frame frame;
        {
            std::unique_lock lock(m_mutex);
            m_cv.wait(lock, [this] { return !m_queue.empty() || !m_recording; });
            if (m_queue.empty()) break;
            frame = std::move(m_queue.front());
            m_queue.pop_front();
        }
        auto i = AMediaCodec_dequeueInputBuffer(m_codec, 100000);
        size_t size = 0, need = static_cast<size_t>(m_w) * m_h * 3 / 2;
        uint8_t* input = i >= 0 ? AMediaCodec_getInputBuffer(m_codec, i, &size) : nullptr;
        if (input && size >= need) {
            convert(frame, input);
            m_lastPts = frame.pts;
            AMediaCodec_queueInputBuffer(m_codec, i, 0, need, frame.pts, 0);
        } else {
            if (i >= 0) AMediaCodec_queueInputBuffer(m_codec, i, 0, 0, frame.pts, 0);
            ++m_dropped;
        }
        drain(false);
        std::lock_guard lock(m_mutex);
        m_free.push_back(std::move(frame.rgba));
    }
    auto i = AMediaCodec_dequeueInputBuffer(m_codec, 2000000);
    if (i >= 0) {
        AMediaCodec_queueInputBuffer(m_codec, i, 0, 0, m_lastPts + 1000000 / m_fps, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
        drain(true);
    } else m_failed = true;

    if (m_track >= 0 && AMediaMuxer_stop(m_muxer) != AMEDIA_OK) m_failed = true;
    bool ok = !m_failed && m_frames > 0;
    release();
    { std::lock_guard lock(m_mutex); m_free.clear(); }
    notify(ok ? "Video tersimpan: " + m_path : "Gagal membuat video.", ok);
    m_busy = false;
}

void Recorder::release() {
    if (m_codec) { AMediaCodec_stop(m_codec); AMediaCodec_delete(m_codec); m_codec = nullptr; }
    if (m_muxer) { AMediaMuxer_delete(m_muxer); m_muxer = nullptr; }
    if (m_fd >= 0) { close(m_fd); m_fd = -1; }
}

std::string Recorder::status() const {
    return fmt::format("Status: {}\nFrame ditulis: {}\nFrame hilang: {}",
        m_recording ? (m_paused ? "jeda" : "merekam") : (m_busy ? "memproses" : "siap"),
        m_frames.load(), m_dropped.load());
}
