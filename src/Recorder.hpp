#pragma once
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct AMediaCodec;
struct AMediaMuxer;

class Recorder {
public:
    static Recorder& get();
    bool start(std::string& message);
    void stop();
    void togglePause();
    void capture(int width, int height); // dipanggil di thread GL
    bool recording() const { return m_recording; }
    bool paused() const { return m_paused; }
    std::string status() const;

private:
    using Clock = std::chrono::steady_clock;
    struct Frame { std::vector<uint8_t> rgba; int w, h; int64_t pts; };
    void encodeLoop();
    void drain(bool end);
    void convert(Frame const& f, uint8_t* out);
    void release();

    std::atomic<bool> m_recording{false}, m_paused{false}, m_busy{false}, m_failed{false};
    std::atomic<int> m_frames{0}, m_dropped{0};
    std::thread m_thread;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<Frame> m_queue;
    std::vector<std::vector<uint8_t>> m_free;
    Clock::time_point m_start, m_pauseStart, m_next;
    Clock::duration m_pausedTotal{};
    AMediaCodec* m_codec = nullptr;
    AMediaMuxer* m_muxer = nullptr;
    int m_fd = -1, m_track = -1, m_w = 0, m_h = 0, m_fps = 60;
    int64_t m_lastPts = 0;
    std::string m_path;
};
