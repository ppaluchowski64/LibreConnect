#include "FileEntry.h"
#include "FileUtils.h"

#include <Packable.h>
#include <optional>
#include <string>
#include <filesystem>

#if defined(__linux__) || defined(__APPLE__) || defined(__ANDROID__)
#include <sys/stat.h>
#endif

FileEntry::FileEntry(
    std::string entryName,
    std::string parentPath,
    const std::optional<uint64_t> entrySize,
    const FileType entryType,
    const std::optional<int64_t> entryLastModTime,
    const std::optional<int64_t> entryCreationTime
)
    : name(std::move(entryName))
    , path(std::move(parentPath))
    , size(entrySize)
    , type(entryType)
    , lastModTime(entryLastModTime)
    , creationTime(entryCreationTime) {}

FileEntry::FileEntry(const std::filesystem::path& filepath) {
#if defined(__linux__) || defined(__APPLE__) || defined(__ANDROID__)
    struct stat st{};
    if (::stat(filepath.c_str(), &st) != 0) {
        return;
    }

    std::string filename = filepath.filename().string();
    const bool isDir = S_ISDIR(st.st_mode);
    const bool isReg = S_ISREG(st.st_mode);

    name = filename;
    std::error_code ec;
    const auto absPath = std::filesystem::absolute(filepath, ec);
    path = (ec ? filepath : absPath).parent_path().string();
    size = isReg ? std::optional<uint64_t>(static_cast<uint64_t>(st.st_size)) : std::nullopt;
    type = DetectFileTypeFromName(filename, isDir);
    lastModTime = static_cast<int64_t>(st.st_mtime);
#if defined(__APPLE__)
    creationTime = static_cast<int64_t>(st.st_birthtimespec.tv_sec);
#else
    creationTime = std::nullopt;
#endif
#else
    std::error_code ec;
    if (!std::filesystem::exists(filepath, ec) || ec)
        return;

    name = filepath.filename().string();
    path = std::filesystem::absolute(filepath, ec).parent_path().string();

    try {
        if (std::filesystem::is_regular_file(filepath))
            size = std::filesystem::file_size(filepath);
        else
            size = std::nullopt;
    } catch (const std::filesystem::filesystem_error&) {
        size = std::nullopt;
    }

    type = DetectFileType(filepath);
    lastModTime = GetFileLastModTime(filepath);
    creationTime = GetFileCreationTime(filepath);
#endif
}

std::optional<std::string> FileEntry::GetName() const {
    return name;
}

std::optional<std::string> FileEntry::GetPath() const {
    return path;
}

std::optional<uint64_t> FileEntry::GetSize() const {
    return size;
}

std::optional<FileType> FileEntry::GetType() const {
    return type;
}

std::optional<int64_t> FileEntry::GetLastModTime() const {
    return lastModTime;
}

std::optional<int64_t> FileEntry::GetCreationTime() const {
    return creationTime;
}

void FileEntry::SetPath(std::optional<std::string> newPath) {
    path = std::move(newPath);
}

void FileEntry::Serialize(std::vector<uint8_t>& buffer, size_t& offset) const {
    SerializeObject(name, buffer, offset);
    SerializeObject(path, buffer, offset);
    SerializeObject(size, buffer, offset);
    SerializeObject(type, buffer, offset);
    SerializeObject(lastModTime, buffer, offset);
    SerializeObject(creationTime, buffer, offset);
}

void FileEntry::Deserialize(const std::vector<uint8_t>& buffer, size_t& offset) {
    DeserializeObject(name, buffer, offset);
    DeserializeObject(path, buffer, offset);
    DeserializeObject(size, buffer, offset);
    DeserializeObject(type, buffer, offset);
    DeserializeObject(lastModTime, buffer, offset);
    DeserializeObject(creationTime, buffer, offset);
}

size_t FileEntry::GetSerializedSize() const {
    return GetObjectSerializedSize(name) +
           GetObjectSerializedSize(path) +
           GetObjectSerializedSize(size) +
           GetObjectSerializedSize(type) +
           GetObjectSerializedSize(lastModTime) +
           GetObjectSerializedSize(creationTime);
}

void FileEntry::SerializeWithSharedPath(std::vector<uint8_t>& buffer, size_t& offset, const std::string& sharedParentPath) const {
    SerializeObject(name, buffer, offset);
    const bool matchesShared = !sharedParentPath.empty() && path.has_value() && *path == sharedParentPath;
    if (matchesShared) {
        const std::optional<std::string> emptyOpt = std::nullopt;
        SerializeObject(emptyOpt, buffer, offset);
    } else {
        SerializeObject(path, buffer, offset);
    }
    SerializeObject(size, buffer, offset);
    SerializeObject(type, buffer, offset);
    SerializeObject(lastModTime, buffer, offset);
    SerializeObject(creationTime, buffer, offset);
}

void FileEntry::DeserializeWithSharedPath(const std::vector<uint8_t>& buffer, size_t& offset, const std::string& sharedParentPath) {
    DeserializeObject(name, buffer, offset);
    DeserializeObject(path, buffer, offset);
    if (!path.has_value() && !sharedParentPath.empty()) {
        path = sharedParentPath;
    }
    DeserializeObject(size, buffer, offset);
    DeserializeObject(type, buffer, offset);
    DeserializeObject(lastModTime, buffer, offset);
    DeserializeObject(creationTime, buffer, offset);
}

size_t FileEntry::GetSerializedSizeWithSharedPath(const std::string& sharedParentPath) const {
    const bool matchesShared = !sharedParentPath.empty() && path.has_value() && *path == sharedParentPath;
    const size_t pathWireSize = matchesShared ? sizeof(uint8_t) : GetObjectSerializedSize(path);
    return GetObjectSerializedSize(name) +
           pathWireSize +
           GetObjectSerializedSize(size) +
           GetObjectSerializedSize(type) +
           GetObjectSerializedSize(lastModTime) +
           GetObjectSerializedSize(creationTime);
}
