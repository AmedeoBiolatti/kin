// kin_pack: a game's content folder as one .kinpak archive, and back.
//
//   kin_pack create <folder> <pack> [--force] [--exclude <pattern>]... [--texture <pattern>=<use>]...
//                                               pack a folder (skipped when the pack is up to date); editor
//                                               sources and the files each pattern names are left out
//                                               (kin::content_pack_excludes). --texture: the images a pattern
//                                               names go in block-compressed, under their own names, as <use>
//                                               says: colour, normal, data, or keep (as they are; the first
//                                               pattern that names a file has it)
//   kin_pack list <pack>                        the files in a pack, with their sizes
//   kin_pack verify <pack>                      check every file against its checksum
//   kin_pack extract <pack> <folder>            unpack into a folder
//
// Exit codes: 0 done, 1 failed, 2 bad arguments.

#include "texture_encode.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <kin/assets/content.hpp>
#include <kin/core/jobs.hpp>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

namespace fs = std::filesystem;

std::string utf8(const fs::path& path) {
    const std::u8string text = path.generic_u8string();
    return {reinterpret_cast<const char*>(text.data()), text.size()};
}

fs::path from_utf8(std::string_view text) {
    return fs::path{std::u8string{reinterpret_cast<const char8_t*>(text.data()), text.size()}};
}

// A command-line argument as a path: argv is in the system's encoding, which
// is how std::filesystem takes a narrow string.
fs::path arg_path(std::string_view arg) {
    return fs::path{std::string{arg}};
}

int usage() {
    std::cerr
        << "usage: kin_pack create <folder> <pack> [--force] [--exclude <pattern>]... [--texture <pattern>=<use>]...\n"
           "       kin_pack list <pack>\n"
           "       kin_pack verify <pack>\n"
           "       kin_pack extract <pack> <folder>\n";
    return 2;
}

std::shared_ptr<const kin::ContentPack> open_pack(const fs::path& file) {
    std::string error;
    std::shared_ptr<const kin::ContentPack> pack = kin::ContentPack::open(file, &error);
    if (!pack) {
        std::cerr << "kin_pack: " << error << '\n';
    }
    return pack;
}

// --texture: the files `pattern` names, compressed for `use` (none: kept as they are).
struct TextureRule {
    std::string pattern;
    std::optional<kin_pack::TextureUse> use;
};

const TextureRule* rule_for(std::string_view path, const std::vector<TextureRule>& rules) {
    const auto it = std::ranges::find_if(
        rules, [&](const TextureRule& rule) { return kin::content_pattern_matches(rule.pattern, path); });
    return it != rules.end() && it->use ? &*it : nullptr;
}

std::optional<std::string> read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    return in ? std::optional{std::string{std::istreambuf_iterator<char>(in), {}}} : std::nullopt;
}

bool write_file(const fs::path& path, std::string_view text) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(text.data(), static_cast<std::streamsize>(text.size()));
    return static_cast<bool>(out);
}

// The compressed textures of a pack, kept beside it (<pack>.textures/) by what they were made of, so that only a
// changed image is encoded again; and the rules the pack was made with, as another set makes another pack.
class Textures {
public:
    Textures(const fs::path& pack, std::vector<TextureRule> rules) : _dir(pack), _rules(std::move(rules)) {
        _dir += ".textures";
        std::ostringstream made_with;
        made_with << kin_pack::texture_encoder_version << '\n';
        for (const TextureRule& rule : _rules) {
            made_with << rule.pattern << '=' << (rule.use ? static_cast<int>(*rule.use) : -1) << '\n';
        }
        _made_with = made_with.str();
    }

    const std::vector<TextureRule>& rules() const { return _rules; }
    // The pack there was made with these rules.
    bool same_rules() const {
        const std::optional<std::string> last = read_file(_dir / "rules.txt");
        return _rules.empty() ? !last : last == _made_with;
    }

    // What `path` goes into the pack as; nothing: as it is.
    std::optional<std::string> replace(std::string_view path, std::string_view bytes) {
        const TextureRule* rule = rule_for(path, _rules);
        const std::span<const kin::u8> file{reinterpret_cast<const kin::u8*>(bytes.data()), bytes.size()};
        if (!rule || kin::is_compressed_image(file)) {
            return std::nullopt;
        }
        // Two 64-bit hashes (FNV-1a from two starts) of the image and its use.
        const auto hash = [&](kin::u64 h) {
            for (const char c : bytes) {
                h = (h ^ static_cast<kin::u8>(c)) * 0x100000001B3ull;
            }
            return (h ^ static_cast<kin::u64>(*rule->use)) * 0x100000001B3ull;
        };
        char name[40];
        std::snprintf(name, sizeof(name), "%016llx%016llx",
                      static_cast<unsigned long long>(hash(0xCBF29CE484222325ull)),
                      static_cast<unsigned long long>(hash(0x9E3779B97F4A7C15ull)));
        const fs::path made = _dir / (std::string{name} + ".dds"), refused = _dir / (std::string{name} + ".keep");
        if (std::optional<std::string> kept = read_file(made); kept && !kept->empty()) {
            _used.insert(made.filename());
            ++_compressed;
            return kept;
        }
        if (const std::optional<std::string> why = read_file(refused); why && !why->empty()) {
            _used.insert(refused.filename());
            std::cout << "kin_pack: " << path << *why << '\n';
            return std::nullopt;
        }
        const kin::Image image = kin::decode_image(file, path);
        if (!image.valid()) {
            _failed = std::string{path} + " is not an image kin reads";
            return std::nullopt;
        }
        const kin::CompressedImage encoded = kin_pack::encode_texture(image, *rule->use, _jobs);
        const double quality = kin_pack::texture_quality(image, encoded, *rule->use);
        std::error_code error;
        fs::create_directories(_dir, error);
        if (quality < kin_pack::least_texture_quality) {
            char why[120];
            std::snprintf(why, sizeof(why), " kept as it is: compressed it would show (%.1f dB; %.0f is the least)",
                          quality, kin_pack::least_texture_quality);
            std::cout << "kin_pack: " << path << why << '\n';
            write_file(refused, why);
            _used.insert(refused.filename());
            return std::nullopt;
        }
        const std::vector<kin::u8> dds = kin_pack::write_dds(encoded);
        std::string out{reinterpret_cast<const char*>(dds.data()), dds.size()};
        write_file(made, out);
        _used.insert(made.filename());
        ++_compressed;
        ++_encoded;
        return out;
    }

    // After the pack is written: its rules kept for the next time, the textures it has no more let go.
    void finish() {
        std::error_code error;
        if (_rules.empty()) {
            fs::remove_all(_dir, error);
            return;
        }
        fs::create_directories(_dir, error);
        write_file(_dir / "rules.txt", _made_with);
        std::vector<fs::path> stale;
        for (const fs::directory_entry& entry : fs::directory_iterator(_dir, error)) {
            const fs::path ext = entry.path().extension();
            if ((ext == ".dds" || ext == ".keep") && !_used.contains(entry.path().filename())) {
                stale.push_back(entry.path());
            }
        }
        for (const fs::path& file : stale) {
            fs::remove(file, error);
        }
    }

    const std::string& failed() const { return _failed; }
    std::size_t compressed() const { return _compressed; }
    std::size_t encoded() const { return _encoded; }

private:
    fs::path _dir;
    std::vector<TextureRule> _rules;
    std::string _made_with, _failed;
    std::set<fs::path> _used;
    std::size_t _compressed = 0, _encoded = 0;
    kin::JobSystem _jobs;
};

// The pack holds exactly the folder's files (as write_content_pack picks
// them), at their sizes, and was written after the newest of them.
bool up_to_date(const fs::path& dir, const fs::path& out, const std::vector<std::string>& exclude,
                const Textures& textures) {
    std::error_code error;
    if (!fs::is_regular_file(out, error) || !textures.same_rules()) {
        return false;
    }
    const std::shared_ptr<const kin::ContentPack> pack = kin::ContentPack::open(out);
    if (!pack) {
        return false;
    }
    const fs::file_time_type packed = fs::last_write_time(out, error);
    if (error) {
        return false;
    }
    std::vector<std::pair<std::string, std::uintmax_t>> files;
    for (auto it = fs::recursive_directory_iterator(dir, error); !error && it != fs::recursive_directory_iterator();
         it.increment(error)) {
        if (utf8(it->path().filename()).starts_with('.')) {
            if (it->is_directory(error)) {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (!it->is_regular_file(error)) {
            continue;
        }
        std::string path = utf8(it->path().lexically_relative(dir));
        if (kin::content_pack_excludes(path, exclude)) {
            continue;
        }
        if (it->last_write_time(error) > packed) {
            return false;
        }
        files.emplace_back(std::move(path), it->file_size(error));
    }
    if (error || files.size() != pack->entries().size()) {
        return false;
    }
    std::ranges::sort(files);
    for (std::size_t i = 0; i < files.size(); ++i) {
        const kin::ContentPack::Entry& entry = pack->entries()[i];
        // (A texture's size is its compressed one's.)
        if (entry.path != files[i].first ||
            (entry.size != files[i].second && !rule_for(entry.path, textures.rules()))) {
            return false;
        }
    }
    return true;
}

int create(const fs::path& dir, const fs::path& out, bool force, const std::vector<std::string>& exclude,
           std::vector<TextureRule> rules) {
    Textures textures{out, std::move(rules)};
    if (!force && up_to_date(dir, out, exclude, textures)) {
        std::cout << "kin_pack: " << out.string() << " is up to date\n";
        return 0;
    }
    const kin::ContentPackWriteResult result = kin::write_content_pack(
        dir, out, {.exclude = exclude, .replace = [&](std::string_view path, std::string_view bytes) {
                       return textures.replace(path, bytes);
                   }});
    if (!result.ok || !textures.failed().empty()) {
        std::cerr << "kin_pack: " << (result.ok ? textures.failed() : result.error) << '\n';
        if (result.ok) {
            std::error_code error;
            fs::remove(out, error); // not taken for up to date next time
        }
        return 1;
    }
    textures.finish();
    std::cout << "kin_pack: " << out.string() << ": " << result.files << " files, " << result.bytes << " bytes";
    if (result.excluded) {
        std::cout << " (" << result.excluded << " left out, " << result.excluded_bytes << " bytes)";
    }
    if (textures.compressed()) {
        std::cout << " (" << textures.compressed() << " textures compressed, " << textures.encoded() << " of them now)";
    }
    std::cout << '\n';
    return 0;
}

int list(const fs::path& file) {
    const std::shared_ptr<const kin::ContentPack> pack = open_pack(file);
    if (!pack) {
        return 1;
    }
    for (const kin::ContentPack::Entry& entry : pack->entries()) {
        std::cout << entry.size << '\t' << entry.path << '\n';
    }
    return 0;
}

int verify(const fs::path& file) {
    const std::shared_ptr<const kin::ContentPack> pack = open_pack(file);
    if (!pack) {
        return 1;
    }
    std::string error;
    if (!pack->verify(&error)) {
        std::cerr << "kin_pack: " << file.string() << ": " << error << '\n';
        return 1;
    }
    std::cout << "kin_pack: " << file.string() << ": " << pack->entries().size() << " files check out\n";
    return 0;
}

int extract(const fs::path& file, const fs::path& dir) {
    const std::shared_ptr<const kin::ContentPack> pack = open_pack(file);
    if (!pack) {
        return 1;
    }
    for (const kin::ContentPack::Entry& entry : pack->entries()) {
        const fs::path target = dir / from_utf8(entry.path); // paths were checked on open: none leave `dir`
        std::error_code error;
        fs::create_directories(target.parent_path(), error);
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        const std::span<const std::byte> bytes = pack->bytes(entry);
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!out) {
            std::cerr << "kin_pack: cannot write " << target.string() << '\n';
            return 1;
        }
    }
    std::cout << "kin_pack: " << pack->entries().size() << " files into " << dir.string() << '\n';
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    std::vector<std::string_view> args(argv + 1, argv + argc);
    const bool force = std::erase(args, std::string_view{"--force"}) > 0;
    std::vector<std::string> exclude;
    std::vector<TextureRule> textures;
    for (auto it = args.begin(); it != args.end();) {
        if (*it != "--exclude" && *it != "--texture") {
            ++it;
            continue;
        }
        if (it + 1 == args.end()) {
            return usage();
        }
        const std::string_view value = *(it + 1);
        if (*it == "--exclude") {
            exclude.emplace_back(value);
        } else {
            const std::size_t equals = value.rfind('=');
            const std::string_view use = equals == std::string_view::npos ? "" : value.substr(equals + 1);
            if (use != "colour" && use != "normal" && use != "data" && use != "keep") {
                std::cerr << "kin_pack: --texture " << value << ": say colour, normal, data or keep after a '='\n";
                return 2;
            }
            textures.push_back({.pattern = std::string{value.substr(0, equals)},
                                .use = use == "colour"   ? std::optional{kin_pack::TextureUse::Colour}
                                       : use == "normal" ? std::optional{kin_pack::TextureUse::Normal}
                                       : use == "data"   ? std::optional{kin_pack::TextureUse::Data}
                                                         : std::nullopt});
        }
        it = args.erase(it, it + 2);
    }
    if (args.empty()) {
        return usage();
    }
    const std::string_view command = args[0];
    if (command == "create" && args.size() == 3) {
        return create(arg_path(args[1]), arg_path(args[2]), force, exclude, std::move(textures));
    }
    if (!exclude.empty() || !textures.empty()) {
        return usage();
    }
    if (command == "list" && args.size() == 2) {
        return list(arg_path(args[1]));
    }
    if (command == "verify" && args.size() == 2) {
        return verify(arg_path(args[1]));
    }
    if (command == "extract" && args.size() == 3) {
        return extract(arg_path(args[1]), arg_path(args[2]));
    }
    return usage();
}
