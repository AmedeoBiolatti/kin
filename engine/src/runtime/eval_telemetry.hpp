#pragma once
// Opt-in evaluation output. No file, counter collection or formatting in ordinary runs.
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <kin/renderer/backend.hpp>
#include <stdexcept>
#include <string_view>
namespace kin::detail {
class EvalTelemetry {
public:
    EvalTelemetry() {
        if (const auto* path = std::getenv("KIN_EVAL_FRAME_LOG"); path && *path) {
            _start = std::chrono::steady_clock::now();
            _out.open(path, std::ios::binary);
            if (!_out)
                throw std::runtime_error("cannot open KIN_EVAL_FRAME_LOG");
            _out << std::setprecision(12);
        }
    }
    explicit operator bool() const { return _out.is_open(); }
    double pipeline_prewarm_ms = -1;
    void record(std::string_view view, i64 frame, double interval, double work, double update, double render,
                double present, const RendererBackendStats& stats) {
        if (!_out.is_open())
            return;
        // View identifiers are generated/validated by the evaluation adapters.
        _out << "{\"schema\":\"kin.eval-frame/1\",\"view\":\"";
        for (char c : view) {
            if (c == '"' || c == '\\')
                _out << '\\';
            if (static_cast<unsigned char>(c) >= 32)
                _out << c;
        }
        _out << "\",\"frame\":" << frame;
        if (frame == 0) {
            const auto elapsed = std::chrono::steady_clock::now() - _start;
            _out << ",\"startup_ms\":" << std::chrono::duration<double, std::milli>(elapsed).count();
            if (pipeline_prewarm_ms >= 0)
                _out << ",\"pipeline_prewarm_ms\":" << pipeline_prewarm_ms;
        }
        _out << ",\"cpu\":{\"interval_ms\":" << interval << ",\"work_ms\":" << work
             << ",\"update_ms\":" << update << ",\"render_ms\":" << render << ",\"present_ms\":" << present
             << "},\"memory\":{\"owned_bytes\":" << stats.gpu_memory.payload_bytes();
        if (stats.gpu_memory.available)
            _out << ",\"peak_owned_bytes\":" << stats.gpu_memory.peak_payload_bytes
                 << ",\"allocation_failures\":" << stats.gpu_memory.allocation_failures;
        if (const auto rss = resident_bytes())
            _out << ",\"rss_bytes\":" << rss;
        if (const auto rss = peak_rss_bytes())
            _out << ",\"peak_rss_bytes\":" << rss;
        _out << ",\"pooled_texture_bytes\":" << stats.gpu_memory.pooled_texture_bytes
             << ",\"staging_bytes\":" << stats.upload_staging_bytes
             << ",\"allocations\":" << stats.gpu_memory.allocations << ",\"releases\":" << stats.gpu_memory.releases
             << "},\"copies\":{\"count\":" << stats.texture_copies << ",\"bytes\":" << stats.texture_copy_bytes
             << "},\"gpu\":{\"method\":\"fence_completion_estimate\",\"sample_serial\":" << stats.gpu_frames_sampled
             << ",\"latest_ms\":" << stats.last_gpu_frame_ms
             << ",\"source_frame\":null,\"percentiles_valid\":false}}\n";
        if (!_out)
            throw std::runtime_error("evaluation frame log write failed");
    }

private:
    static u64 resident_bytes();
    static u64 peak_rss_bytes();
    std::chrono::steady_clock::time_point _start{};
    std::ofstream _out;
};
} // namespace kin::detail
