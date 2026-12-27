#include <kin/assets/content.hpp>

#include <kin/platform/log.hpp>

#include <SDL3/SDL.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <shared_mutex>
#include <stdexcept>
#include <utility>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#if defined(__ANDROID__)
#include <android/asset_manager.h>
#include <android/asset_manager_jni.h>
#include <jni.h>
#endif

#include "content_io.hpp"

namespace kin {

static_assert(std::endian::native == std::endian::little, "kin packs are read in place as little-endian");

namespace {

// A pack is a header, the files' bytes (each starting on a 16-byte boundary)
// and an index after them:
//
//   header  magic[8] "KINPAK\x1A\n"; u32 version; u32 entry count;
//           u64 index offset; u32 index size; u32 index CRC-32
//   index   per entry, in path order: u64 offset; u64 size; u32 CRC-32;
//           u32 path length; path (UTF-8, '/'-separated, relative)
constexpr std::array<char, 8> PackMagic{'K', 'I', 'N', 'P', 'A', 'K', '\x1A', '\n'};
constexpr u32 PackVersion = 1;
constexpr std::size_t HeaderSize = 32;
constexpr std::size_t EntryFixedSize = 24;
constexpr u64 FileAlignment = 16;

const std::array<u32, 256>& crc_table() {
    static const std::array<u32, 256> table = [] {
        std::array<u32, 256> result{};
        for (u32 i = 0; i < 256; ++i) {
            u32 c = i;
            for (int k = 0; k < 8; ++k) {
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            }
            result[i] = c;
        }
        return result;
    }();
    return table;
}

u32 crc32_update(u32 crc, const std::byte* data, std::size_t size) {
    const auto& table = crc_table();
    crc = ~crc;
    for (std::size_t i = 0; i < size; ++i) {
        crc = table[(crc ^ std::to_integer<u32>(data[i])) & 0xFF] ^ (crc >> 8);
    }
    return ~crc;
}

template<typename T>
T read_le(const std::byte* at) {
    T value;
    std::memcpy(&value, at, sizeof(T));
    return value;
}

template<typename T>
void append_le(std::string& out, T value) {
    char bytes[sizeof(T)];
    std::memcpy(bytes, &value, sizeof(T));
    out.append(bytes, sizeof(T));
}

std::string utf8(const std::filesystem::path& path) {
    const std::u8string text = path.generic_u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

// A path as SDL takes it: UTF-8, with the platform's separators.
std::string utf8_native(const std::filesystem::path& path) {
    const std::u8string text = path.u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

std::filesystem::path from_utf8(std::string_view text) {
    return std::filesystem::path{std::u8string{reinterpret_cast<const char8_t*>(text.data()), text.size()}};
}

// A relative, '/'-separated path that stays inside the pack.
bool valid_entry_path(std::string_view path) {
    if (path.empty() || path.front() == '/' || path.back() == '/' || path.find('\\') != std::string_view::npos ||
        path.find('\0') != std::string_view::npos) {
        return false;
    }
    std::size_t start = 0;
    while (start <= path.size()) {
        const std::size_t end = std::min(path.find('/', start), path.size());
        const std::string_view part = path.substr(start, end - start);
        if (part.empty() || part == "." || part == "..") {
            return false;
        }
        start = end + 1;
    }
    return true;
}

bool equal_ignoring_case(std::string_view a, std::string_view b) {
    return std::ranges::equal(a, b, [](char x, char y) {
        const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
        return lower(x) == lower(y);
    });
}

std::filesystem::path normalized(const std::filesystem::path& path) {
    std::error_code error;
    std::filesystem::path absolute = std::filesystem::absolute(path, error);
    std::filesystem::path result = (error ? path : absolute).lexically_normal();
    if (!result.has_filename() && result.has_relative_path()) {
        result = result.parent_path(); // "a/b/" is the folder "a/b"
    }
    return result;
}

void set_error(std::string* error, std::string message) {
    if (error) {
        *error = std::move(message);
    }
}

std::optional<std::string> read_disk_file(const std::filesystem::path& path) {
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error)) {
        return std::nullopt;
    }
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return std::nullopt;
    }
    std::string bytes;
    if (const std::uintmax_t size = std::filesystem::file_size(path, error); !error) {
        bytes.resize_and_overwrite(static_cast<std::size_t>(size), [&](char* to, std::size_t room) {
            file.read(to, static_cast<std::streamsize>(room));
            return static_cast<std::size_t>(file.gcount());
        });
    }
    // What the file has past the size it said (it grew, or its size is not known).
    for (std::array<char, 4096> more; file;) {
        file.read(more.data(), static_cast<std::streamsize>(more.size()));
        bytes.append(more.data(), static_cast<std::size_t>(file.gcount()));
    }
    if (file.bad()) {
        return std::nullopt;
    }
    return bytes;
}

struct Mount {
    std::filesystem::path point; // normalized, absolute
    // The same through the file system: symlinks resolved, Windows short
    // names long. Code that makes paths canonical (the Lua loaders do) reaches
    // the pack this way.
    std::filesystem::path canonical;
    std::shared_ptr<const ContentPack> pack;
    // Set for a MemoryContent's pack: it unmounts itself when it is destroyed.
    std::weak_ptr<const MemoryContent> memory;
    bool from_memory = false;
};

std::filesystem::path canonical_form(const std::filesystem::path& point) {
    std::error_code error;
    std::filesystem::path result = std::filesystem::weakly_canonical(point, error);
    return error ? point : normalized(result);
}

struct Mounts {
    std::shared_mutex mutex;
    std::vector<Mount> list; // longest mount point first, so nested mounts win
};

Mounts& mounts() {
    static Mounts state;
    return state;
}

// Where `path` is in a mounted pack: the pack, and the path inside it ("" for
// the mount point itself). Locked only after the mounts' lock is released: the
// last owner of a MemoryContent unmounts it.
struct PackLocation {
    std::shared_ptr<const ContentPack> pack;
    std::string inner;
    std::weak_ptr<const MemoryContent> memory;
};

std::optional<PackLocation> locate(const std::filesystem::path& path) {
    Mounts& state = mounts();
    std::shared_lock lock{state.mutex};
    if (state.list.empty()) {
        return std::nullopt;
    }
    const std::filesystem::path query = normalized(path);
    const auto inside = [&](const std::filesystem::path& point) -> std::optional<std::string> {
        const std::filesystem::path relative = query.lexically_relative(point);
        if (relative.empty()) {
            return std::nullopt;
        }
        std::string inner = utf8(relative);
        if (inner == ".." || inner.starts_with("../")) {
            return std::nullopt;
        }
        return inner == "." ? std::string{} : inner;
    };
    for (const Mount& mount : state.list) {
        std::optional<std::string> inner = inside(mount.point);
        if (!inner && mount.canonical != mount.point) {
            inner = inside(mount.canonical);
        }
        if (inner) {
            return PackLocation{mount.pack, std::move(*inner), mount.memory};
        }
    }
    return std::nullopt;
}

const ContentPack::Entry* find_entry(const PackLocation& location) {
    const ContentPack::Entry* entry = location.pack->find(location.inner);
    if (!entry && !location.inner.empty()) {
        if (const ContentPack::Entry* similar = location.pack->find_ignoring_case(location.inner)) {
            // Found on a case-insensitive disk while it was made, missing now.
            KIN_LOG_ERROR_F("content", "content file not found: letter case differs from the packed file",
                            (LogFields{{.name = "path", .value = location.inner},
                                       {.name = "packed", .value = similar->path},
                                       {.name = "pack", .value = location.pack->file().string()}}));
        }
    }
    return entry;
}

struct FoundRoot {
    std::mutex mutex;
    std::filesystem::path root;
};

FoundRoot& found_root() {
    static FoundRoot state;
    return state;
}

} // namespace

// --- ContentPack -----------------------------------------------------------

ContentPack::~ContentPack() {
#if defined(_WIN32)
    if (_data) {
        UnmapViewOfFile(_data);
    }
    if (_mapping) {
        CloseHandle(static_cast<HANDLE>(_mapping));
    }
#else
#if defined(__ANDROID__)
    if (_mapping) {
        AAsset_close(static_cast<AAsset*>(_mapping)); // its buffer is _data
        return;
    }
#endif
    if (_data) {
        munmap(const_cast<std::byte*>(_data), _size);
    }
#endif
}

#if defined(__ANDROID__)
namespace {

// The app's AssetManager, from SDL's activity; kept for the life of the process.
AAssetManager* android_asset_manager() {
    static AAssetManager* const manager = []() -> AAssetManager* {
        auto* env = static_cast<JNIEnv*>(SDL_GetAndroidJNIEnv());
        auto activity = static_cast<jobject>(SDL_GetAndroidActivity());
        if (!env || !activity) {
            return nullptr;
        }
        AAssetManager* result = nullptr;
        jclass type = env->GetObjectClass(activity);
        jmethodID get_assets = env->GetMethodID(type, "getAssets", "()Landroid/content/res/AssetManager;");
        jobject assets = get_assets ? env->CallObjectMethod(activity, get_assets) : nullptr;
        if (env->ExceptionCheck()) {
            env->ExceptionClear();
        }
        if (assets) {
            // The native manager is valid while its Java object is: keep that alive.
            result = AAssetManager_fromJava(env, env->NewGlobalRef(assets));
            env->DeleteLocalRef(assets);
        }
        env->DeleteLocalRef(type);
        env->DeleteLocalRef(activity);
        return result;
    }();
    return manager;
}

} // namespace

std::shared_ptr<const ContentPack> ContentPack::open_android_asset(std::string_view name, std::string* error) {
    const std::string asset_name{name};
    const std::string shown = "apk:" + asset_name;
    AAssetManager* manager = android_asset_manager();
    if (!manager) {
        set_error(error, "no Android asset manager for " + shown);
        return nullptr;
    }
    AAsset* asset = AAssetManager_open(manager, asset_name.c_str(), AASSET_MODE_BUFFER);
    if (!asset) {
        set_error(error, "cannot open " + shown);
        return nullptr;
    }
    std::shared_ptr<ContentPack> pack{new ContentPack};
    pack->_file = std::filesystem::path{"/android_asset"} / asset_name;
    pack->_mapping = asset; // closed by the destructor
    // A stored (uncompressed) asset's buffer is the APK's own mapped bytes; a
    // compressed one would be inflated into memory here.
    pack->_data = static_cast<const std::byte*>(AAsset_getBuffer(asset));
    pack->_size = static_cast<std::size_t>(AAsset_getLength64(asset));
    if (!pack->_data) {
        set_error(error, "cannot map " + shown);
        return nullptr;
    }
    if (pack->_size < HeaderSize) {
        set_error(error, shown + " is not a kin pack (too short)");
        return nullptr;
    }
    if (!read_index(*pack, shown, error)) {
        return nullptr;
    }
    return pack;
}
#endif

std::shared_ptr<const ContentPack> ContentPack::open(const std::filesystem::path& file, std::string* error) {
    std::shared_ptr<ContentPack> pack{new ContentPack};
    pack->_file = file;
    const std::string name = file.string();

#if defined(_WIN32)
    HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        set_error(error, "cannot open " + name);
        return nullptr;
    }
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(handle, &size) || size.QuadPart < static_cast<LONGLONG>(HeaderSize)) {
        CloseHandle(handle);
        set_error(error, name + " is not a kin pack (too short)");
        return nullptr;
    }
    HANDLE mapping = CreateFileMappingW(handle, nullptr, PAGE_READONLY, 0, 0, nullptr);
    CloseHandle(handle);
    if (!mapping) {
        set_error(error, "cannot map " + name);
        return nullptr;
    }
    pack->_mapping = mapping;
    pack->_data = static_cast<const std::byte*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
    pack->_size = static_cast<std::size_t>(size.QuadPart);
    if (!pack->_data) {
        set_error(error, "cannot map " + name);
        return nullptr;
    }
#else
    const int fd = ::open(file.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        set_error(error, "cannot open " + name);
        return nullptr;
    }
    struct stat info {};
    if (fstat(fd, &info) != 0 || info.st_size < static_cast<off_t>(HeaderSize)) {
        ::close(fd);
        set_error(error, name + " is not a kin pack (too short)");
        return nullptr;
    }
    void* data = mmap(nullptr, static_cast<std::size_t>(info.st_size), PROT_READ, MAP_PRIVATE, fd, 0);
    ::close(fd);
    if (data == MAP_FAILED) {
        set_error(error, "cannot map " + name);
        return nullptr;
    }
    pack->_data = static_cast<const std::byte*>(data);
    pack->_size = static_cast<std::size_t>(info.st_size);
#endif
    if (!read_index(*pack, name, error)) {
        return nullptr;
    }
    return pack;
}

bool ContentPack::read_index(ContentPack& pack_ref, const std::string& name, std::string* error) {
    ContentPack* const pack = &pack_ref;
    const std::byte* base = pack->_data;
    if (std::memcmp(base, PackMagic.data(), PackMagic.size()) != 0) {
        set_error(error, name + " is not a kin pack");
        return false;
    }
    const u32 version = read_le<u32>(base + 8);
    if (version != PackVersion) {
        set_error(error, name + " is pack version " + std::to_string(version) + "; this build reads version " +
                             std::to_string(PackVersion));
        return false;
    }
    const u32 count = read_le<u32>(base + 12);
    const u64 index_offset = read_le<u64>(base + 16);
    const u32 index_size = read_le<u32>(base + 24);
    const u32 index_crc = read_le<u32>(base + 28);
    if (index_offset < HeaderSize || index_offset > pack->_size || index_size > pack->_size - index_offset) {
        set_error(error, name + " is damaged (index out of range)");
        return false;
    }
    const std::byte* index = base + index_offset;
    if (crc32_update(0, index, index_size) != index_crc) {
        set_error(error, name + " is damaged (index checksum)");
        return false;
    }
    pack->_entries.reserve(count);
    std::size_t at = 0;
    for (u32 i = 0; i < count; ++i) {
        if (index_size - at < EntryFixedSize) {
            set_error(error, name + " is damaged (index too short)");
            return false;
        }
        Entry entry;
        entry.offset = read_le<u64>(index + at);
        entry.size = read_le<u64>(index + at + 8);
        entry.crc32 = read_le<u32>(index + at + 16);
        const u32 length = read_le<u32>(index + at + 20);
        at += EntryFixedSize;
        if (index_size - at < length) {
            set_error(error, name + " is damaged (index too short)");
            return false;
        }
        entry.path.assign(reinterpret_cast<const char*>(index + at), length);
        at += length;
        if (!valid_entry_path(entry.path)) {
            set_error(error, name + " has an invalid path: " + entry.path);
            return false;
        }
        if (entry.offset < HeaderSize || entry.offset > index_offset || entry.size > index_offset - entry.offset) {
            set_error(error, name + " is damaged (" + entry.path + " out of range)");
            return false;
        }
        if (!pack->_entries.empty() && pack->_entries.back().path >= entry.path) {
            set_error(error, name + " is damaged (index out of order at " + entry.path + ")");
            return false;
        }
        pack->_entries.push_back(std::move(entry));
    }
    return true;
}

const ContentPack::Entry* ContentPack::find(std::string_view path) const {
    const auto found = std::ranges::lower_bound(_entries, path, {}, [](const Entry& e) -> std::string_view {
        return e.path;
    });
    return found != _entries.end() && found->path == path ? &*found : nullptr;
}

const ContentPack::Entry* ContentPack::find_ignoring_case(std::string_view path) const {
    const auto found = std::ranges::find_if(_entries, [&](const Entry& e) { return equal_ignoring_case(e.path, path); });
    return found != _entries.end() ? &*found : nullptr;
}

std::span<const std::byte> ContentPack::bytes(const Entry& entry) const {
    if (_memory_owner) {
        return _memory_bytes[static_cast<std::size_t>(&entry - _entries.data())];
    }
    return {_data + entry.offset, static_cast<std::size_t>(entry.size)};
}

bool ContentPack::verify(std::string* error) const {
    if (_memory_owner) {
        return true; // made from bytes in memory: there is no file to go bad
    }
    for (const Entry& entry : _entries) {
        const std::span<const std::byte> data = bytes(entry);
        if (crc32_update(0, data.data(), data.size()) != entry.crc32) {
            set_error(error, entry.path + " does not match its checksum");
            return false;
        }
    }
    return true;
}

// --- Writing ---------------------------------------------------------------

namespace {

// `text` matched by `pattern`: '*' any run of characters, '?' any one.
bool glob_matches(std::string_view pattern, std::string_view text) {
    std::size_t p = 0, t = 0, star = std::string_view::npos, resume = 0;
    while (t < text.size()) {
        if (p < pattern.size() && pattern[p] != '*' && (pattern[p] == '?' || pattern[p] == text[t])) {
            ++p;
            ++t;
        } else if (p < pattern.size() && pattern[p] == '*') {
            star = p++;
            resume = t;
        } else if (star != std::string_view::npos) {
            p = star + 1;
            t = ++resume;
        } else {
            return false;
        }
    }
    while (p < pattern.size() && pattern[p] == '*') {
        ++p;
    }
    return p == pattern.size();
}

} // namespace

bool is_editor_source_file(std::string_view file_name) {
    const std::size_t dot = file_name.rfind('.');
    if (dot == std::string_view::npos || dot == 0) {
        return false;
    }
    std::string ext{file_name.substr(dot + 1)};
    std::ranges::transform(ext, ext.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; });
    if (ext.starts_with("blend") && std::ranges::all_of(ext.substr(5), [](char c) { return c >= '0' && c <= '9'; })) {
        return true; // Blender's file, and its numbered backups (.blend1, .blend2)
    }
    static constexpr std::array<std::string_view, 12> sources{"psd", "psb", "xcf", "kra", "aseprite", "ase",
                                                              "spp", "ztl", "zpr", "ma", "mb", "max"};
    return std::ranges::find(sources, ext) != sources.end();
}

bool content_pack_excludes(std::string_view path, std::span<const std::string> exclude) {
    const std::size_t slash = path.rfind('/');
    const std::string_view name = slash == std::string_view::npos ? path : path.substr(slash + 1);
    if (is_editor_source_file(name)) {
        return true;
    }
    return std::ranges::any_of(exclude,
                               [&](const std::string& pattern) { return content_pattern_matches(pattern, path); });
}

bool content_pattern_matches(std::string_view pattern, std::string_view path) {
    const std::size_t slash = path.rfind('/');
    const bool whole = pattern.find('/') != std::string_view::npos || slash == std::string_view::npos;
    return glob_matches(pattern, whole ? path : path.substr(slash + 1));
}

ContentPackWriteResult write_content_pack(const std::filesystem::path& dir, const std::filesystem::path& out,
                                          const ContentPackOptions& options) {
    ContentPackWriteResult result;
    std::error_code error;
    if (!std::filesystem::is_directory(dir, error)) {
        result.error = dir.string() + " is not a folder";
        return result;
    }

    struct Source {
        std::string path;
        std::filesystem::path file;
    };
    std::vector<Source> sources;
    for (auto it = std::filesystem::recursive_directory_iterator(dir, error);
         !error && it != std::filesystem::recursive_directory_iterator(); it.increment(error)) {
        const std::string name = utf8(it->path().filename());
        if (name.starts_with('.')) {
            if (it->is_directory(error)) {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (!it->is_regular_file(error)) {
            continue;
        }
        const std::string path = utf8(it->path().lexically_relative(dir));
        if (content_pack_excludes(path, options.exclude)) {
            ++result.excluded;
            result.excluded_bytes += it->file_size(error);
            error.clear();
            continue;
        }
        if (!valid_entry_path(path)) {
            result.error = "cannot pack " + it->path().string() + ": its path cannot be stored";
            return result;
        }
        sources.push_back({path, it->path()});
    }
    if (error) {
        result.error = "cannot list " + dir.string() + ": " + error.message();
        return result;
    }
    std::ranges::sort(sources, {}, &Source::path);

    std::filesystem::create_directories(out.parent_path().empty() ? "." : out.parent_path(), error);
    std::filesystem::path temp = out;
    temp += ".partial";
    std::ofstream file(temp, std::ios::binary | std::ios::trunc);
    if (!file) {
        result.error = "cannot write " + temp.string();
        return result;
    }

    std::string header(HeaderSize, '\0');
    file.write(header.data(), static_cast<std::streamsize>(header.size()));
    u64 offset = HeaderSize;
    std::string index;
    for (const Source& source : sources) {
        std::optional<std::string> bytes = read_disk_file(source.file);
        if (bytes && options.replace) {
            if (std::optional<std::string> other = options.replace(source.path, *bytes)) {
                bytes = std::move(other);
            }
        }
        if (!bytes) {
            result.error = "cannot read " + source.file.string();
            file.close();
            std::filesystem::remove(temp, error);
            return result;
        }
        const u64 padding = (FileAlignment - offset % FileAlignment) % FileAlignment;
        const std::string zeros(static_cast<std::size_t>(padding), '\0');
        file.write(zeros.data(), static_cast<std::streamsize>(zeros.size()));
        offset += padding;
        file.write(bytes->data(), static_cast<std::streamsize>(bytes->size()));

        append_le<u64>(index, offset);
        append_le<u64>(index, bytes->size());
        append_le<u32>(index, crc32_update(0, reinterpret_cast<const std::byte*>(bytes->data()), bytes->size()));
        append_le<u32>(index, static_cast<u32>(source.path.size()));
        index += source.path;
        offset += bytes->size();
        result.bytes += bytes->size();
    }
    file.write(index.data(), static_cast<std::streamsize>(index.size()));

    header.clear();
    header.append(PackMagic.data(), PackMagic.size());
    append_le<u32>(header, PackVersion);
    append_le<u32>(header, static_cast<u32>(sources.size()));
    append_le<u64>(header, offset);
    append_le<u32>(header, static_cast<u32>(index.size()));
    append_le<u32>(header, crc32_update(0, reinterpret_cast<const std::byte*>(index.data()), index.size()));
    file.seekp(0);
    file.write(header.data(), static_cast<std::streamsize>(header.size()));
    file.close();
    if (!file) {
        result.error = "cannot write " + temp.string();
        std::filesystem::remove(temp, error);
        return result;
    }
    std::filesystem::rename(temp, out, error);
    if (error) {
        result.error = "cannot replace " + out.string() + ": " + error.message();
        std::filesystem::remove(temp, error);
        return result;
    }
    result.ok = true;
    result.files = sources.size();
    return result;
}

// --- Mounts and reads ------------------------------------------------------

namespace {

void add_mount(Mount entry) {
    Mounts& state = mounts();
    std::unique_lock lock{state.mutex};
    std::erase_if(state.list, [&](const Mount& m) { return m.point == entry.point; });
    state.list.push_back(std::move(entry));
    std::ranges::stable_sort(state.list, std::greater<>{}, [](const Mount& m) { return m.point.native().size(); });
}

} // namespace

void mount_content_pack(const std::filesystem::path& mount_point, std::shared_ptr<const ContentPack> pack) {
    const std::filesystem::path point = normalized(mount_point);
    add_mount({.point = point, .canonical = canonical_form(point), .pack = std::move(pack)});
}

std::shared_ptr<const MemoryContent> MemoryContent::create(Files files) {
    for (const auto& [name, bytes] : files) {
        if (!valid_entry_path(name)) {
            throw std::invalid_argument("invalid memory content path: " + name);
        }
    }
    static std::atomic<u64> next{1};
    std::shared_ptr<MemoryContent> content{new MemoryContent};
    content->_root =
        normalized(std::filesystem::temp_directory_path() / ".kin-memory-content" / std::to_string(next.fetch_add(1)));
    content->_files = std::make_shared<const Files>(std::move(files));
    // A map keeps its files in path order, as a pack's index is.
    std::shared_ptr<ContentPack> pack{new ContentPack};
    pack->_file = content->_root;
    pack->_memory_owner = content->_files;
    for (const auto& [name, bytes] : *content->_files) {
        pack->_entries.push_back({.path = name, .offset = 0, .size = bytes.size(), .crc32 = 0});
        pack->_memory_bytes.push_back(std::as_bytes(std::span{bytes.data(), bytes.size()}));
    }
    content->_pack = pack;
    // Its root is a name, not a folder, but under the temp folder, which a path
    // canonical code resolves may name differently (a symlink, RUNNER~1).
    add_mount({.point = content->_root,
               .canonical = canonical_form(content->_root),
               .pack = std::move(pack),
               .memory = content,
               .from_memory = true});
    return content;
}

MemoryContent::~MemoryContent() {
    Mounts& state = mounts();
    std::unique_lock lock{state.mutex};
    std::erase_if(state.list, [&](const Mount& m) { return m.pack == _pack; });
}

void unmount_content_pack(const std::filesystem::path& mount_point) {
    Mounts& state = mounts();
    std::unique_lock lock{state.mutex};
    const std::filesystem::path point = normalized(mount_point);
    std::erase_if(state.list, [&](const Mount& m) { return m.point == point; });
}

void unmount_all_content_packs() {
    Mounts& state = mounts();
    std::unique_lock lock{state.mutex};
    // Live MemoryContents stay mounted: they unmount themselves.
    std::erase_if(state.list, [](const Mount& m) { return !m.from_memory; });
}

std::shared_ptr<const MemoryContent> memory_content_for(const std::filesystem::path& path) {
    const std::optional<PackLocation> location = locate(path);
    return location ? location->memory.lock() : nullptr;
}
std::shared_ptr<const ContentPack> content_pack_for(const std::filesystem::path& path) {
    std::optional<PackLocation> location = locate(path);
    return location ? location->pack : nullptr;
}

std::optional<std::string> read_content_file(const std::filesystem::path& path) {
    if (const std::optional<PackLocation> location = locate(path)) {
        const ContentPack::Entry* entry = find_entry(*location);
        if (!entry) {
            return std::nullopt;
        }
        const std::span<const std::byte> bytes = location->pack->bytes(*entry);
        return std::string{reinterpret_cast<const char*>(bytes.data()), bytes.size()};
    }
    return read_disk_file(path);
}

std::optional<std::string> read_content_text(const std::filesystem::path& path) {
    std::optional<std::string> text = read_content_file(path);
    if (text && text->find('\r') != std::string::npos) {
        std::string lf;
        lf.reserve(text->size());
        for (std::size_t i = 0; i < text->size(); ++i) {
            if ((*text)[i] != '\r' || i + 1 >= text->size() || (*text)[i + 1] != '\n') {
                lf += (*text)[i];
            }
        }
        *text = std::move(lf);
    }
    return text;
}

std::optional<ContentBytes> view_content_file(const std::filesystem::path& path) {
    if (const std::optional<PackLocation> location = locate(path)) {
        const ContentPack::Entry* entry = find_entry(*location);
        if (!entry) {
            return std::nullopt;
        }
        return ContentBytes{location->pack->bytes(*entry), location->pack};
    }
    std::optional<std::string> bytes = read_disk_file(path);
    if (!bytes) {
        return std::nullopt;
    }
    auto owner = std::make_shared<const std::string>(std::move(*bytes));
    return ContentBytes{std::as_bytes(std::span{owner->data(), owner->size()}), owner};
}

bool content_file_exists(const std::filesystem::path& path) {
    if (const std::optional<PackLocation> location = locate(path)) {
        return !location->inner.empty() && location->pack->find(location->inner);
    }
    std::error_code error;
    return std::filesystem::is_regular_file(path, error);
}

bool is_content_path(const std::filesystem::path& path) {
    if (path.empty() || path.has_root_path()) {
        return false;
    }
    const std::filesystem::path normal = path.lexically_normal();
    return normal != "." && *normal.begin() != "..";
}

bool content_directory_exists(const std::filesystem::path& path) {
    if (const std::optional<PackLocation> location = locate(path)) {
        if (location->inner.empty()) {
            return true;
        }
        const std::string prefix = location->inner + "/";
        const auto& entries = location->pack->entries();
        const auto found = std::ranges::lower_bound(entries, prefix, {}, [](const ContentPack::Entry& e) -> std::string_view {
            return e.path;
        });
        return found != entries.end() && found->path.starts_with(prefix);
    }
    std::error_code error;
    return std::filesystem::is_directory(path, error);
}

std::optional<u64> content_file_size(const std::filesystem::path& path) {
    if (const std::optional<PackLocation> location = locate(path)) {
        const ContentPack::Entry* entry = location->inner.empty() ? nullptr : location->pack->find(location->inner);
        return entry ? std::optional<u64>{entry->size} : std::nullopt;
    }
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error)) {
        return std::nullopt;
    }
    const std::uintmax_t size = std::filesystem::file_size(path, error);
    return error ? std::nullopt : std::optional<u64>{size};
}

std::vector<std::filesystem::path> list_content_files(const std::filesystem::path& dir, bool recursive) {
    std::vector<std::filesystem::path> files;
    if (const std::optional<PackLocation> location = locate(dir)) {
        const std::string prefix = location->inner.empty() ? std::string{} : location->inner + "/";
        const auto& entries = location->pack->entries();
        auto it = std::ranges::lower_bound(entries, prefix, {}, [](const ContentPack::Entry& e) -> std::string_view {
            return e.path;
        });
        for (; it != entries.end() && it->path.starts_with(prefix); ++it) {
            const std::string_view rest = std::string_view{it->path}.substr(prefix.size());
            if (!recursive && rest.find('/') != std::string_view::npos) {
                continue;
            }
            files.push_back(dir / from_utf8(rest));
        }
        return files;
    }
    std::error_code error;
    if (!std::filesystem::is_directory(dir, error)) {
        return files;
    }
    const auto add = [&](const std::filesystem::directory_entry& entry) {
        std::error_code ignored;
        if (entry.is_regular_file(ignored)) {
            files.push_back(entry.path());
        }
    };
    if (recursive) {
        for (auto it = std::filesystem::recursive_directory_iterator(dir, error);
             !error && it != std::filesystem::recursive_directory_iterator(); it.increment(error)) {
            add(*it);
        }
    } else {
        for (auto it = std::filesystem::directory_iterator(dir, error);
             !error && it != std::filesystem::directory_iterator(); it.increment(error)) {
            add(*it);
        }
    }
    std::ranges::sort(files);
    return files;
}

// --- SDL streams -----------------------------------------------------------

namespace {

struct ContentStream {
    ContentBytes content;
    std::size_t at = 0;
};

Sint64 SDLCALL stream_size(void* data) {
    return static_cast<Sint64>(static_cast<ContentStream*>(data)->content.bytes.size());
}

Sint64 SDLCALL stream_seek(void* data, Sint64 offset, SDL_IOWhence whence) {
    auto* stream = static_cast<ContentStream*>(data);
    const auto size = static_cast<Sint64>(stream->content.bytes.size());
    Sint64 from = 0;
    if (whence == SDL_IO_SEEK_CUR) {
        from = static_cast<Sint64>(stream->at);
    } else if (whence == SDL_IO_SEEK_END) {
        from = size;
    }
    const Sint64 to = from + offset;
    if (to < 0) {
        SDL_SetError("content stream: seek before the start");
        return -1;
    }
    stream->at = static_cast<std::size_t>(std::min(to, size));
    return static_cast<Sint64>(stream->at);
}

std::size_t SDLCALL stream_read(void* data, void* out, std::size_t size, SDL_IOStatus* status) {
    auto* stream = static_cast<ContentStream*>(data);
    const std::size_t left = stream->content.bytes.size() - stream->at;
    const std::size_t count = std::min(size, left);
    std::memcpy(out, stream->content.bytes.data() + stream->at, count);
    stream->at += count;
    if (count < size) {
        *status = SDL_IO_STATUS_EOF;
    }
    return count;
}

bool SDLCALL stream_close(void* data) {
    delete static_cast<ContentStream*>(data);
    return true;
}

} // namespace

SDL_IOStream* open_content_stream(const std::filesystem::path& path) {
    if (!locate(path)) {
        // On disk: SDL reads it as it goes (a large font is not read whole).
        return SDL_IOFromFile(utf8_native(path).c_str(), "rb");
    }
    std::optional<ContentBytes> content = view_content_file(path);
    if (!content) {
        SDL_SetError("content file not found: %s", path.string().c_str());
        return nullptr;
    }
    SDL_IOStreamInterface iface;
    SDL_INIT_INTERFACE(&iface);
    iface.size = stream_size;
    iface.seek = stream_seek;
    iface.read = stream_read;
    iface.close = stream_close;
    auto* stream = new ContentStream{std::move(*content)};
    SDL_IOStream* io = SDL_OpenIO(&iface, stream);
    if (!io) {
        delete stream;
    }
    return io;
}

// --- Finding the content ---------------------------------------------------

std::filesystem::path executable_dir() {
    if (const char* base = SDL_GetBasePath()) {
        return std::filesystem::path{std::u8string{reinterpret_cast<const char8_t*>(base)}}.lexically_normal();
    }
    std::error_code error;
    return std::filesystem::current_path(error);
}

namespace {

// Uses `candidate` (a folder or a pack) as the content; empty if it is neither.
std::filesystem::path use_content(const std::filesystem::path& candidate, std::string_view source) {
    std::error_code error;
    if (std::filesystem::is_directory(candidate, error)) {
        const std::filesystem::path root = normalized(candidate);
        KIN_LOG_INFO_F("content", "content folder",
                       (LogFields{{.name = "root", .value = root.string()}, {.name = "from", .value = std::string{source}}}));
        return root;
    }
    if (std::filesystem::is_regular_file(candidate, error)) {
        std::string why;
        std::shared_ptr<const ContentPack> pack = ContentPack::open(candidate, &why);
        if (!pack) {
            KIN_LOG_ERROR_F("content", "content pack unreadable",
                            (LogFields{{.name = "pack", .value = candidate.string()}, {.name = "error", .value = why}}));
            return {};
        }
        std::filesystem::path root = normalized(candidate);
        root.replace_extension();
        KIN_LOG_INFO_F("content", "content pack",
                       (LogFields{{.name = "pack", .value = candidate.string()},
                                  {.name = "root", .value = root.string()},
                                  {.name = "files", .value = std::to_string(pack->entries().size())},
                                  {.name = "from", .value = std::string{source}}}));
        mount_content_pack(root, std::move(pack));
        return root;
    }
    return {};
}

std::filesystem::path remember(std::filesystem::path root) {
    FoundRoot& state = found_root();
    std::lock_guard lock{state.mutex};
    state.root = root;
    return root;
}

} // namespace

std::filesystem::path find_content_root(const ContentSearch& search, int argc, char** argv) {
    // Arguments and variables are in the system's encoding, as std::filesystem
    // takes a narrow string.
    std::optional<std::filesystem::path> override_path;
    std::string_view override_source;
    for (int i = 1; argv && i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg.starts_with("--content=")) {
            override_path = std::filesystem::path{std::string{arg.substr(10)}};
            override_source = "--content";
        } else if (arg == "--content" && i + 1 < argc) {
            override_path = std::filesystem::path{argv[++i]};
            override_source = "--content";
        }
    }
    if (!override_path) {
        if (const char* env = std::getenv("KIN_CONTENT"); env && *env) {
            override_path = std::filesystem::path{env};
            override_source = "KIN_CONTENT";
        }
    }
    if (override_path && !search.allow_override) {
        KIN_LOG_WARN_F("content", "the game uses its own content only",
                       (LogFields{{.name = "ignored", .value = std::string{override_source}}}));
        override_path.reset();
    }
    if (override_path) {
        std::filesystem::path root = use_content(*override_path, override_source);
        if (root.empty()) {
            KIN_LOG_ERROR_F("content", "content not found",
                            (LogFields{{.name = "path", .value = override_path->string()},
                                       {.name = "from", .value = std::string{override_source}}}));
        }
        return remember(std::move(root));
    }

    std::vector<std::string> tried;
    if (!search.dev_dir.empty()) {
        if (std::filesystem::path root = use_content(search.dev_dir, "source folder"); !root.empty()) {
            return remember(std::move(root));
        }
        tried.push_back(search.dev_dir.string());
    }
#if defined(__ANDROID__)
    // An Android app's content is a pack in its APK's assets (kin_android_app).
    {
        const std::string asset = search.name + ".kinpak";
        std::string why;
        if (std::shared_ptr<const ContentPack> pack = ContentPack::open_android_asset(asset, &why)) {
            const std::filesystem::path root = std::filesystem::path{"/android_asset"} / search.name;
            KIN_LOG_INFO_F("content", "content pack",
                           (LogFields{{.name = "pack", .value = "apk:" + asset},
                                      {.name = "root", .value = root.string()},
                                      {.name = "files", .value = std::to_string(pack->entries().size())},
                                      {.name = "from", .value = "the APK"}}));
            mount_content_pack(root, std::move(pack));
            return remember(root);
        }
        tried.push_back(why);
    }
#endif
    const std::filesystem::path beside = executable_dir();
    const std::filesystem::path pack = beside / (search.name + ".kinpak");
    std::error_code error;
    if (std::filesystem::is_regular_file(pack, error)) {
        return remember(use_content(pack, "beside the executable"));
    }
    tried.push_back(pack.string());
    if (std::filesystem::path root = use_content(beside / search.name, "beside the executable"); !root.empty()) {
        return remember(std::move(root));
    }
    tried.push_back((beside / search.name).string());

    std::string looked;
    for (const std::string& path : tried) {
        looked += looked.empty() ? path : ", " + path;
    }
    KIN_LOG_ERROR_F("content", "content not found",
                    (LogFields{{.name = "name", .value = search.name}, {.name = "tried", .value = looked}}));
    return remember({});
}

std::filesystem::path content_root() {
    FoundRoot& state = found_root();
    std::lock_guard lock{state.mutex};
    return state.root;
}

} // namespace kin
