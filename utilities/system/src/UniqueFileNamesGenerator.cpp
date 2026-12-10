#include <UniqueFileNamesGenerator.h>

#include <atomic>
#include <charconv>

std::filesystem::path UniqueFileNamesGenerator::s_path{};
std::fstream          UniqueFileNamesGenerator::s_uniqueNamesFile{};
std::string           UniqueFileNamesGenerator::s_prefix{};
std::string           UniqueFileNamesGenerator::s_suffix{};
std::mutex            UniqueFileNamesGenerator::s_mutex{};

namespace {
uint64_t s_counter = 0;

void PersistCounter(const std::filesystem::path& dir, const uint64_t value) {
    std::ofstream out(dir / ".counter.conf", std::ios::out | std::ios::binary | std::ios::trunc);
    if (out.is_open()) {
        out << value;
    }
}
}

void UniqueFileNamesGenerator::SetFilePath(std::filesystem::path& path) {
    std::lock_guard lock(s_mutex);

    if (s_path != path) {
        s_path = path;

        if (s_uniqueNamesFile.is_open()) {
            s_uniqueNamesFile.close();
        }

        const std::filesystem::path counterPath = path / ".counter.conf";
        std::filesystem::create_directories(s_path);

        uint64_t loaded = 0;
        if (std::filesystem::exists(counterPath)) {
            std::ifstream in(counterPath, std::ios::in | std::ios::binary);
            std::string content;
            if (in >> content) {
                std::from_chars(content.data(), content.data() + content.size(), loaded);
            }
        } else {
            PersistCounter(s_path, 0);
#ifdef _WIN32
            SetFileAttributesA(counterPath.string().c_str(), FILE_ATTRIBUTE_HIDDEN);
#endif
        }
        s_counter = loaded;
    }
}

void UniqueFileNamesGenerator::SetFilePrefix(const std::string& prefix) {
    std::lock_guard lock(s_mutex);
    s_prefix = prefix;
}

void UniqueFileNamesGenerator::SetFileSuffix(const std::string& suffix) {
    std::lock_guard lock(s_mutex);
    s_suffix = suffix;
}

std::filesystem::path UniqueFileNamesGenerator::GetFilePath() {
    std::lock_guard lock(s_mutex);
    return s_path;
}

std::string UniqueFileNamesGenerator::GetFilePrefix() {
    std::lock_guard lock(s_mutex);
    return s_prefix;
}

std::string UniqueFileNamesGenerator::GetFileSuffix() {
    std::lock_guard lock(s_mutex);
    return s_suffix;
}

std::string UniqueFileNamesGenerator::GetUniqueName() {
    std::string result;
    GetUniqueName(result);
    return result;
}

void UniqueFileNamesGenerator::GetUniqueName(std::string& value) {
    std::lock_guard lock(s_mutex);
    const uint64_t id = s_counter++;
    value = (s_path / s_prefix).string() + std::to_string(id) + s_suffix;
}
