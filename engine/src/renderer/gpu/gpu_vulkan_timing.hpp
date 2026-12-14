#pragma once
#include "gpu_device.hpp"
#include "gpu_native_ray_resources.hpp"

#include <kin/render3d/debug_stats3d.hpp>

namespace kin::gpu {
// Fixed, per-view query storage. This owner survives every recorded ticket and is
// closed by GpuDevice while Vulkan is still alive, including canceled submissions.
struct NativeGpuQueries {
    static constexpr u32 slots = 9, queries_per_slot = 2 * native_gpu_phase_count3d;
    KinVkContext context{};
    VkQueryPool pool{};
    f64 period_ns = 0;
    u32 valid_bits = 0;
    PFN_vkDestroyQueryPool destroy{};
    PFN_vkCmdWriteTimestamp write{};
    PFN_vkGetQueryPoolResults results{};
    explicit NativeGpuQueries(GpuDevice& device) {
        native_require(kin_vk_context(device.handle(), KIN_VK_BRIDGE_ABI, &context), SDL_GetError());
        const auto load = [&](const char* name) {
            auto function = context.device_proc(context.device, name);
            native_require(function != nullptr, name);
            return function;
        };
        destroy = reinterpret_cast<PFN_vkDestroyQueryPool>(load("vkDestroyQueryPool"));
        write = reinterpret_cast<PFN_vkCmdWriteTimestamp>(load("vkCmdWriteTimestamp"));
        results = reinterpret_cast<PFN_vkGetQueryPoolResults>(load("vkGetQueryPoolResults"));
        auto create = reinterpret_cast<PFN_vkCreateQueryPool>(load("vkCreateQueryPool"));
        auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties>(
            context.instance_proc(context.instance, "vkGetPhysicalDeviceProperties"));
        auto families = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(
            context.instance_proc(context.instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
        native_require(properties && families, "timestamp device queries");
        VkPhysicalDeviceProperties p{};
        properties(context.physical_device, &p);
        period_ns = p.limits.timestampPeriod;
        u32 count = 0;
        families(context.physical_device, &count, nullptr);
        std::vector<VkQueueFamilyProperties> queues(count);
        families(context.physical_device, &count, queues.data());
        native_require(context.queue_family_index < count, "timestamp queue family");
        valid_bits = queues[context.queue_family_index].timestampValidBits;
        native_require(valid_bits && valid_bits <= 64 && period_ns > 0, "Vulkan queue timestamps unsupported");
        VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        info.queryType = VK_QUERY_TYPE_TIMESTAMP;
        info.queryCount = slots * queries_per_slot;
        native_vkcheck(create(context.device, &info, nullptr, &pool), "create timestamp query pool");
    }
    ~NativeGpuQueries() { cleanup(); }
    void cleanup() noexcept {
        if (pool)
            destroy(context.device, pool, nullptr);
        pool = VK_NULL_HANDLE;
    }
    static u64 elapsed_ticks(u64 first, u64 last, u32 bits) {
        return (last - first) & (bits == 64 ? ~u64(0) : (u64(1) << bits) - 1);
    }
};
struct NativeGpuTimestamp {
    std::shared_ptr<NativeGpuQueries> queries;
    std::shared_ptr<NativeGpuResource> query_owner;
    NativeGpuSample3D sample;
    u32 base = 0, written = 0;
    bool active = false, submitted = false, failed = false;
    static void release(void* p) noexcept {
        auto& ticket = *static_cast<NativeGpuTimestamp*>(p);
        ticket.active = false;
        ticket.query_owner.reset();
        ticket.queries.reset();
    }
    static void publish(void* p) noexcept { static_cast<NativeGpuTimestamp*>(p)->submitted = true; }
    // Only used inside the existing native callback; the frame already pins this
    // ticket's query owner before any mark/build/dispatch can be recorded.
    void mark_native(VkCommandBuffer commands, NativeGpuPhase3D phase, bool end) {
        const u32 index = 2 * u32(phase) + u32(end);
        queries->write(commands, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries->pool, base + index);
        written |= 1u << index;
    }
};
class NativeGpuTimer {
public:
    explicit NativeGpuTimer(GpuDevice& device) {
        _queries = std::make_shared<NativeGpuQueries>(device);
        _owner = device.own_native(_queries, [](void* p) noexcept { static_cast<NativeGpuQueries*>(p)->cleanup(); });
        for (u32 i = 0; i < NativeGpuQueries::slots; ++i) {
            auto ticket = std::make_shared<NativeGpuTimestamp>();
            ticket->queries = _queries;
            ticket->query_owner = _owner;
            ticket->base = i * NativeGpuQueries::queries_per_slot;
            auto owner = device.own_native(ticket, NativeGpuTimestamp::release, NativeGpuTimestamp::publish);
            _slots[i] = {std::move(ticket), std::move(owner)};
        }
    }
    void collect(RenderDebugStats3D& stats) {
        stats.native_gpu_timing_supported = _queries->pool != VK_NULL_HANDLE;
        stats.native_gpu_timestamp_period_ns = _queries->period_ns;
        stats.native_gpu_timestamp_valid_bits = _queries->valid_bits;
        stats.native_gpu_query_pools = 1;
        stats.native_gpu_timing_count = 0;
        for (auto& slot : _slots) {
            auto& ticket = *slot.ticket;
            if (!ticket.active || slot.owner.use_count() != 1)
                continue;
            if (!ticket.submitted || ticket.failed) { // canceled/partial records publish no sample
                ticket.active = false;
                continue;
            }
            struct Query {
                u64 ticks, available;
            };
            std::array<Query, NativeGpuQueries::queries_per_slot> data{};
            const auto result = _queries->results(
                _queries->context.device, _queries->pool, ticket.base, NativeGpuQueries::queries_per_slot, sizeof(data),
                data.data(), sizeof(Query), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
            if (result != VK_SUCCESS && result != VK_NOT_READY) {
                _error = "Vulkan timestamp read failed: " + std::to_string(result);
                ++_skipped;
                ticket.active = false;
                continue;
            }
            bool ready = true;
            for (u32 i = 0; i < data.size(); ++i)
                if ((ticket.written & (1u << i)) && !data[i].available)
                    ready = false;
            if (!ready)
                continue; // no WAIT_BIT, fence/availability remain independent admission checks
            auto sample = ticket.sample;
            for (u32 phase = 0; phase < native_gpu_phase_count3d; ++phase) {
                const u32 a = phase * 2, b = a + 1;
                if ((ticket.written & (3u << a)) == (3u << a)) {
                    sample.mask |= 1u << phase;
                    sample.ms[phase] =
                        NativeGpuQueries::elapsed_ticks(data[a].ticks, data[b].ticks, _queries->valid_bits) *
                        _queries->period_ns / 1e6;
                }
            }
            if (sample.mask & (1u << u32(NativeGpuPhase3D::View)))
                stats.native_gpu_timings[stats.native_gpu_timing_count++] = sample;
            ticket.active = false;
        }
        stats.native_gpu_timing_skipped = _skipped;
        stats.native_gpu_timing_error = _error;
    }
    std::shared_ptr<NativeGpuTimestamp> begin(GpuFrame& frame, u64 source_render) {
        for (auto& slot : _slots) {
            auto& ticket = *slot.ticket;
            if (ticket.active || slot.owner.use_count() != 1)
                continue;
            ticket.sample = {};
            ticket.sample.source_render = source_render;
            ticket.written = 0;
            ticket.failed = ticket.submitted = false;
            ticket.active = true;
            const u32 index = 2 * u32(NativeGpuPhase3D::View);
            if (!frame.record_timestamp(slot.owner, {_queries->pool, ticket.base + index,
                                                     NativeGpuQueries::queries_per_slot, ticket.base})) {
                ticket.failed = true;
                _error = SDL_GetError();
                ++_skipped;
                return {};
            }
            ticket.written = 1u << index;
            return slot.ticket;
        }
        ++_skipped; // observation never waits for a query slot
        return {};
    }
    bool mark(GpuFrame& frame, const std::shared_ptr<NativeGpuTimestamp>& ticket, NativeGpuPhase3D phase, bool end) {
        if (!ticket || ticket->failed)
            return false;
        const auto it =
            std::find_if(_slots.begin(), _slots.end(), [&](const Slot& slot) { return slot.ticket == ticket; });
        const u32 index = 2 * u32(phase) + u32(end);
        if (it == _slots.end() || !frame.record_timestamp(it->owner, {_queries->pool, ticket->base + index, 0})) {
            ticket->failed = true;
            _error = SDL_GetError();
            ++_skipped;
            return false;
        }
        ticket->written |= 1u << index;
        return true;
    }

private:
    struct Slot {
        std::shared_ptr<NativeGpuTimestamp> ticket;
        std::shared_ptr<NativeGpuResource> owner;
    };
    std::shared_ptr<NativeGpuQueries> _queries;
    std::shared_ptr<NativeGpuResource> _owner;
    std::array<Slot, NativeGpuQueries::slots> _slots;
    u64 _skipped = 0;
    std::string _error;
};
} // namespace kin::gpu
