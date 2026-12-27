#pragma once

#include <kin/assets/asset_handle.hpp>
#include <kin/assets/asset_manager.hpp>
#include <kin/assets/load_job.hpp>
#include <kin/core/jobs.hpp>
#include <kin/core/types.hpp>

#include <algorithm>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <typeindex>
#include <unordered_map>
#include <vector>

namespace kin {

// Per-asset load lifecycle. Mirrors Bevy's LoadState closely enough for agent
// assertions: NotLoaded (never requested), Loading (in flight), Loaded, Failed.
enum class LoadState {
    NotLoaded,
    Loading,
    Loaded,
    Failed,
};

std::string_view load_state_name(LoadState state);

// Emitted into a per-frame buffer drained at the start of each pump().
struct AssetEvent {
    enum class Kind {
        Added,    // asset (and its own bytes) finished loading
        Modified, // reserved for hot-reload (future)
        Failed,   // loader threw / asset could not be produced
    };

    Kind kind = Kind::Added;
    std::string path;
    AssetType type = AssetType::Unknown;
    u64 request_id = 0;
};

struct AssetServerStats {
    std::size_t pending = 0; // queued + actively loading on workers
    std::size_t loading = 0; // tracked in LoadState::Loading
    std::size_t loaded = 0;
    std::size_t failed = 0;
};

struct AssetServerConfig {
    // Most loads running at once. 0 picks a small default (2).
    int worker_count = 0;
    // Where loads run. Null: default_job_system(), shared with the rest of kin.
    JobSystem* jobs = nullptr;
};

// Async loader signature. Distinct from AssetManager's synchronous Loader<T>:
// it additionally receives a LoadContext so it can declare dependencies.
template<typename T>
using AsyncLoader = std::function<T(const std::filesystem::path&, class LoadContext&)>;

class AssetServer;

// Forward declaration is required before AssetServer refers to the concrete
// typed job in its private commit() declaration. The friend declaration below
// does not introduce a class template for ordinary lookup.
template<typename T>
struct TypedLoadJob;

// Passed to an async loader while it runs on a worker thread. Recording a
// dependency only appends a thunk; the actual enqueue happens later on the main
// thread (during pump), so this never touches the cache off-thread.
class LoadContext {
public:
    template<typename U>
    void require(std::string_view relative_path);

    // Internal: thunks that enqueue dependencies and return their cache keys.
    std::vector<std::function<std::string(AssetServer&, std::span<const std::string>)>> deps;
};

// Bevy-style asynchronous asset server layered additively over AssetManager.
//
// load_async() returns immediately with a handle whose storage is not yet
// loaded; background workers run the loader, and pump() applies completed loads
// on the main thread in deterministic request-id order. The synchronous
// AssetManager API is untouched and shares the same cache storage.
class AssetServer {
public:
    enum class PumpMode {
        Budgeted,          // apply whatever finished; never blocks (windowed)
        DrainToQuiescent,  // block until all in-flight work (incl. deps) is done
    };

    explicit AssetServer(AssetManager& manager, AssetServerConfig config = {});
    ~AssetServer();

    AssetServer(const AssetServer&) = delete;
    AssetServer& operator=(const AssetServer&) = delete;

    // Requests an asset without blocking. Idempotent: repeat calls (or a prior
    // sync load) dedupe to the same cache storage.
    template<typename T>
    AssetHandle<T> load_async(std::string_view relative_path);

    template<typename T>
    LoadState load_state(std::string_view relative_path) const {
        const std::string key = _manager.cache_key<T>(relative_path);
        return effective_state(key);
    }

    // True when the asset and its entire transitive dependency tree are Loaded.
    template<typename T>
    bool ready(std::string_view relative_path) const {
        std::set<std::string> visiting;
        return ready_key(_manager.cache_key<T>(relative_path), visiting);
    }

    // Register a dependency-aware loader for a type. Without one, a type falls
    // back to the AssetManager's synchronous loader (no dependencies).
    template<typename T>
    void register_async_loader(AsyncLoader<T> loader) {
        _async_loaders[std::type_index(typeid(T))] =
            std::make_shared<AsyncLoader<T>>(std::move(loader));
    }

    template<typename T>
    std::string key_for(std::string_view relative_path) const {
        return _manager.cache_key<T>(relative_path);
    }

    // Apply completed loads. In DrainToQuiescent (headless/server) this blocks
    // until everything queued and in flight is resolved, applying in ascending
    // request-id order for run-to-run determinism.
    void pump(PumpMode mode);
    void drain() { pump(PumpMode::DrainToQuiescent); }

    std::span<const AssetEvent> events() const { return _events; }
    AssetServerStats stats() const;

    AssetManager& manager() { return _manager; }

private:
    struct AssetRecord {
        LoadState state = LoadState::NotLoaded;
        // Storage identity separates generations when AssetManager unloads or
        // clears an asset while an async request is still running.
        std::weak_ptr<IAssetStorage> storage;
        // A completed parent stays alive while this server finishes its batch
        // of dependency loads, including cycles with no external handle.
        std::shared_ptr<IAssetStorage> dependency_pin;
    };

    template<typename U>
    friend struct TypedLoadJob;
    friend class LoadContext;

    static std::vector<std::string> asset_locales();
    std::string asset_file(std::string_view path, std::span<const std::string> locales) const;
    template<typename T>
    AssetHandle<T> request(std::string_view path, std::span<const std::string> locales, std::string& key);

    template<typename T>
    AsyncLoader<T> find_async_loader() const {
        if (const auto it = _async_loaders.find(std::type_index(typeid(T)));
            it != _async_loaders.end()) {
            return *std::static_pointer_cast<AsyncLoader<T>>(it->second);
        }
        AssetManager* manager = &_manager;
        return [manager](const std::filesystem::path& resolved, LoadContext&) -> T {
            return manager->run_loader<T>(resolved);
        };
    }

    // Called by TypedLoadJob::apply_on_main on the main thread.
    template<typename T>
    void commit(TypedLoadJob<T>& job);

    // Reconciles the server's lifecycle record with manager storage. The
    // manager can unload or clear an asset without knowing about this server.
    LoadState effective_state(std::string_view key) const;
    bool ready_key(const std::string& key, std::set<std::string>& visiting) const;
    u64 next_request_id() { return _next_id++; }
    void enqueue(std::unique_ptr<LoadJob> job);
    // Loads run on up to _max_tasks tasks on the job system, each taking queued
    // loads until none are left. Call with _mutex held.
    void start_tasks_locked();
    void run_task();
    // Runs one queued load on the calling thread; false when none is queued.
    bool run_one_queued();

    AssetManager& _manager;
    JobSystem* _jobs = nullptr;
    int _max_tasks = 2;

    mutable std::mutex _mutex;
    std::condition_variable _done_cv; // wakes the main thread during drain
    std::deque<std::unique_ptr<LoadJob>> _queue;
    std::vector<std::unique_ptr<LoadJob>> _completed;
    int _active = 0;  // loads running now
    int _tasks = 0;   // tasks submitted and not yet finished
    std::vector<Job<void>> _task_handles;
    bool _stopping = false;

    u64 _next_id = 1;
    // Server-owned lifecycle records. Manager storage remains the shared data
    // owner used by sync and async APIs, and AssetManager keeps the dependency
    // edges this server records (AssetManager::dependencies).
    std::unordered_map<std::string, AssetRecord> _assets;
    std::unordered_map<std::type_index, std::shared_ptr<void>> _async_loaders;
    std::vector<AssetEvent> _events;
};

// Concrete job carrying the typed staging buffer produced off-thread.
template<typename T>
struct TypedLoadJob final : LoadJob {
    std::string key;
    std::string path;
    std::filesystem::path resolved;
    AsyncLoader<T> loader;
    std::shared_ptr<AssetStorage<T>> storage;
    LoadContext ctx;
    std::vector<std::string> locales;
    std::optional<T> staging;
    std::optional<std::string> error;

    void run_off_thread() override {
        try {
            staging = loader(resolved, ctx);
        } catch (const std::exception& e) {
            error = e.what();
        } catch (...) {
            error = "unknown error";
        }
    }

    void apply_on_main(AssetServer& server) override { server.commit(*this); }
};

template<typename U>
void LoadContext::require(std::string_view relative_path) {
    std::string path{relative_path};
    deps.push_back([path](AssetServer& server, std::span<const std::string> locales) {
        std::string key;
        server.request<U>(path, locales, key);
        return key;
    });
}

template<typename T>
void AssetServer::commit(TypedLoadJob<T>& job) {
    const auto record = _assets.find(job.key);
    // A newer request may have replaced the manager storage while this job
    // was running. Its completion belongs to the old generation and must be
    // ignored without touching the new record.
    if (record == _assets.end() || record->second.storage.lock().get() != job.storage.get()) {
        return;
    }

    if (!_manager.is_current_storage_key(job.key, job.storage.get())) {
        // The request was unloaded or superseded while running. Its completion
        // must not repopulate a newer cache entry.
        if (!_manager.contains_key(job.key)) {
            _assets.erase(record);
        }
        return;
    }
    if (job.error.has_value()) {
        record->second.state = LoadState::Failed;
        _events.push_back({AssetEvent::Kind::Failed, job.path, infer_asset_type(job.path), job.request_id});
        return;
    }
    _manager.replace_loaded_key<T>(job.key, job.path, job.resolved, std::move(*job.staging));
    record->second.state = LoadState::Loaded;
    _events.push_back({AssetEvent::Kind::Added, job.path, infer_asset_type(job.path), job.request_id});

    // Enqueue dependencies discovered by the loader and record the edges. This
    // runs on the main thread, so load_async (and its cache access) is safe.
    if (!job.ctx.deps.empty()) {
        record->second.dependency_pin = job.storage;
    }
    std::vector<std::string> edges;
    for (auto& thunk : job.ctx.deps) {
        edges.push_back(thunk(*this, job.locales));
    }
    _manager.set_dependencies(job.key, std::move(edges));
}

template<typename T>
AssetHandle<T> AssetServer::load_async(std::string_view relative_path) {
    std::string key;
    return request<T>(relative_path, asset_locales(), key);
}

template<typename T>
AssetHandle<T> AssetServer::request(std::string_view relative_path, std::span<const std::string> locales,
                                    std::string& key) {
    const std::string file = asset_file(relative_path, locales);
    key = _manager.key_for_file<T>(file);
    std::shared_ptr<AssetStorage<T>> storage = _manager.reserve_storage_key<T>(key);
    AssetHandle<T> handle{storage};
    AssetRecord& record = _assets[key];

    if (storage->is_loaded) {
        record.state = LoadState::Loaded;
        record.storage = storage;
        return handle;
    }
    if (record.state == LoadState::Loading && record.storage.lock().get() == storage.get()) {
        return handle; // already requested
    }

    // AssetManager::unload()/clear() can invalidate storage without knowing
    // about this server. Start a fresh generation and discard old dependency
    // edges instead of trusting stale lifecycle data.
    record.state = LoadState::Loading;
    record.storage = storage;
    record.dependency_pin.reset();
    _manager.set_dependencies(key, {});

    auto job = std::make_unique<TypedLoadJob<T>>();
    job->request_id = next_request_id();
    job->key = key;
    job->path = std::string(relative_path);
    job->storage = storage;
    job->resolved = _manager.root() / file;
    job->locales.assign(locales.begin(), locales.end());
    job->loader = find_async_loader<T>();
    enqueue(std::move(job));
    return handle;
}

} // namespace kin
