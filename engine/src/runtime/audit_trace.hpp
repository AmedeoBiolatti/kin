#pragma once

// A game audit is a separate, bounded headless pass on the render thread.
#ifdef KIN_ENABLE_RENDER_PROBE
#include <kin/core/json.hpp>
#include <kin/core/types.hpp>
#include <cstdlib>
#include <fstream>
#include <stdexcept>
#include <string>
#include <unordered_map>

namespace kin::audit {
class Trace;
inline thread_local Trace* active = nullptr;

class Trace {
public:
    explicit Trace(const char* checks, int count) : frames(count) {
        const std::string list = "," + std::string(checks) + ",";
        ui = list.find(",ui,") != std::string::npos;
        render = list.find(",render,") != std::string::npos;
        scene = list.find(",scene,") != std::string::npos;
        simulation = list.find(",simulation,") != std::string::npos;
        if (const char* path = std::getenv("KIN_AUDIT_CAMERA"))
            camera = path;
        if (const char* sample = std::getenv("KIN_AUDIT_PIXEL"))
            pixel = sample;
        if (const char* route = std::getenv("KIN_AUDIT_INPUT"))
            input = route;
        if (!_out || active)
            throw std::runtime_error("cannot start game audit");
        active = this;
    }
    ~Trace() { active = nullptr; }
    template<class Write>
    void emit(const char* type, Write write) {
        JsonWriter json(_out, false);
        json.begin_object().field("frame", frame).field("kind", type);
        write(json);
        json.end_object();
        _out << '\n';
        if (!_out || _out.tellp() > 64 * 1024 * 1024)
            throw std::runtime_error("audit trace failed or exceeded 64 MiB, use a shorter case");
    }
    u32 id(const void* ptr) { return _ids.try_emplace(ptr, u32(_ids.size() + 1)).first->second; }
    int frame = 0, frames, views = 0;
    u32 next_mesh = 0;
    i32 width = 0, height = 0;
    std::unordered_map<const void*, unsigned> ui_flags;
    bool ui, render, scene, simulation;
    std::string camera, pixel, input;
    std::size_t triangles = 0;
    std::unordered_map<const void*, u32> meshes;

private:
    std::ofstream _out{"audit.jsonl", std::ios::binary};
    std::unordered_map<const void*, u32> _ids;
};

template<class Rect>
void rect(JsonWriter& json, const char* name, Rect r) {
    json.key(name).begin_array().value(r.x).value(r.y).value(r.w).value(r.h).end_array();
}
} // namespace kin::audit
#endif
