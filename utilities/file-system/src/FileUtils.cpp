#include "FileUtils.h"
#include "FileEntry.h"

#include <array>
#include <cctype>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <optional>
#include <string_view>
#include <unordered_map>

#ifdef __linux__
    #include <unistd.h>
    #include <fcntl.h>
    #include <sys/syscall.h>
    #include <linux/stat.h>
#endif

namespace {
const std::unordered_map<std::string_view, FileType>& ExtensionTypeMap() {
    static const std::unordered_map<std::string_view, FileType> kMap = {
        // Text
        {"txt", FileType::Text}, {"log", FileType::Text}, {"md", FileType::Text},
        {"markdown", FileType::Text}, {"csv", FileType::Text}, {"tsv", FileType::Text},
        {"json", FileType::Text}, {"xml", FileType::Text}, {"yaml", FileType::Text},
        {"yml", FileType::Text}, {"ini", FileType::Text}, {"cfg", FileType::Text},
        {"rtf", FileType::Text}, {"html", FileType::Text}, {"htm", FileType::Text},
        {"sgml", FileType::Text}, {"tex", FileType::Text}, {"adoc", FileType::Text},
        {"rst", FileType::Text},
        // Image
        {"png", FileType::Image}, {"jpg", FileType::Image}, {"jpeg", FileType::Image},
        {"bmp", FileType::Image}, {"gif", FileType::Image}, {"tiff", FileType::Image},
        {"tif", FileType::Image}, {"webp", FileType::Image}, {"svg", FileType::Image},
        {"ico", FileType::Image}, {"heic", FileType::Image}, {"heif", FileType::Image},
        {"raw", FileType::Image}, {"cr2", FileType::Image}, {"nef", FileType::Image},
        {"orf", FileType::Image}, {"arw", FileType::Image}, {"psd", FileType::Image},
        {"xcf", FileType::Image}, {"ai", FileType::Image}, {"eps", FileType::Image},
        {"dng", FileType::Image}, {"ppm", FileType::Image}, {"pgm", FileType::Image},
        {"pbm", FileType::Image}, {"pcx", FileType::Image}, {"tga", FileType::Image},
        {"exr", FileType::Image}, {"hdr", FileType::Image},
        // Video
        {"mp4", FileType::Video}, {"mkv", FileType::Video}, {"mov", FileType::Video},
        {"avi", FileType::Video}, {"wmv", FileType::Video}, {"flv", FileType::Video},
        {"webm", FileType::Video}, {"mpeg", FileType::Video}, {"mpg", FileType::Video},
        {"3gp", FileType::Video}, {"m4v", FileType::Video}, {"ts", FileType::Video},
        {"mts", FileType::Video}, {"m2ts", FileType::Video}, {"vob", FileType::Video},
        {"f4v", FileType::Video}, {"mxf", FileType::Video}, {"ogv", FileType::Video},
        {"rm", FileType::Video}, {"rmvb", FileType::Video}, {"asf", FileType::Video},
        {"divx", FileType::Video}, {"xvid", FileType::Video}, {"flv1", FileType::Video},
        {"movx", FileType::Video}, {"mjpeg", FileType::Video},
        // Audio
        {"mp3", FileType::Audio}, {"wav", FileType::Audio}, {"ogg", FileType::Audio},
        {"flac", FileType::Audio}, {"aac", FileType::Audio}, {"m4a", FileType::Audio},
        {"wma", FileType::Audio}, {"opus", FileType::Audio}, {"amr", FileType::Audio},
        {"aiff", FileType::Audio}, {"alac", FileType::Audio}, {"mid", FileType::Audio},
        {"midi", FileType::Audio}, {"caf", FileType::Audio}, {"dsf", FileType::Audio},
        {"dff", FileType::Audio}, {"pcm", FileType::Audio}, {"ra", FileType::Audio},
        {"mp2", FileType::Audio}, {"ac3", FileType::Audio}, {"eac3", FileType::Audio},
        {"wv", FileType::Audio}, {"tta", FileType::Audio},
        // Document
        {"pdf", FileType::Document}, {"doc", FileType::Document}, {"docx", FileType::Document},
        {"odt", FileType::Document}, {"xls", FileType::Document}, {"xlsx", FileType::Document},
        {"ods", FileType::Document}, {"ppt", FileType::Document}, {"pptx", FileType::Document},
        {"odp", FileType::Document}, {"epub", FileType::Document}, {"djvu", FileType::Document},
        {"cbz", FileType::Document}, {"cbr", FileType::Document}, {"opf", FileType::Document},
        {"xps", FileType::Document}, {"pages", FileType::Document}, {"numbers", FileType::Document},
        {"key", FileType::Document}, {"vsdx", FileType::Document}, {"odg", FileType::Document},
        {"odf", FileType::Document}, {"fods", FileType::Document}, {"sxc", FileType::Document},
        {"sxi", FileType::Document}, {"dox", FileType::Document}, {"mobi", FileType::Document},
        {"lit", FileType::Document}, {"azw", FileType::Document}, {"azw3", FileType::Document},
        {"cbt", FileType::Document}, {"cba", FileType::Document},
        // Archive
        {"zip", FileType::Archive}, {"rar", FileType::Archive}, {"7z", FileType::Archive},
        {"tar", FileType::Archive}, {"gz", FileType::Archive}, {"bz2", FileType::Archive},
        {"xz", FileType::Archive}, {"tgz", FileType::Archive}, {"iso", FileType::Archive},
        {"cab", FileType::Archive}, {"ar", FileType::Archive}, {"lz", FileType::Archive},
        {"lzma", FileType::Archive}, {"z", FileType::Archive}, {"jar", FileType::Archive},
        {"war", FileType::Archive}, {"ear", FileType::Archive}, {"cpio", FileType::Archive},
        {"shar", FileType::Archive}, {"ace", FileType::Archive}, {"uue", FileType::Archive},
        {"bz", FileType::Archive}, {"xz2", FileType::Archive},
        // Executable
        {"exe", FileType::Executable}, {"dll", FileType::Executable}, {"so", FileType::Executable},
        {"dylib", FileType::Executable}, {"bin", FileType::Executable}, {"o", FileType::Executable},
        {"obj", FileType::Executable}, {"wasm", FileType::Executable}, {"out", FileType::Executable},
        {"app", FileType::Executable}, {"elf", FileType::Executable}, {"a", FileType::Executable},
        {"lib", FileType::Executable}, {"dmg", FileType::Executable}, {"msi", FileType::Executable},
        {"vxd", FileType::Executable}, {"sys", FileType::Executable}, {"drv", FileType::Executable},
        {"ipa", FileType::Executable}, {"apk", FileType::Executable}, {"x", FileType::Executable},
        {"deb", FileType::Executable}, {"rpm", FileType::Executable}, {"bat", FileType::Executable},
        {"cmd", FileType::Executable}, {"sh", FileType::Executable},
    };
    return kMap;
}
}

FileType DetectFileTypeFromName(const std::string_view filename, const bool isDirectory) {
    if (isDirectory) {
        return FileType::Directory;
    }

    const size_t dotPos = filename.rfind('.');
    if (dotPos == std::string_view::npos || dotPos == 0 || dotPos + 1 >= filename.size()) {
        return FileType::Unknown;
    }

    const std::string_view rawExt = filename.substr(dotPos + 1);
    if (rawExt.size() > 16) {
        return FileType::Unknown;
    }

    std::array<char, 16> lowerBuf{};
    for (size_t i = 0; i < rawExt.size(); ++i) {
        lowerBuf[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(rawExt[i])));
    }

    const std::string_view lowerExt(lowerBuf.data(), rawExt.size());
    const auto& map = ExtensionTypeMap();
    const auto it = map.find(lowerExt);
    return (it != map.end()) ? it->second : FileType::Unknown;
}

std::optional<FileType> DetectFileType(const std::filesystem::path& path) {
    std::error_code ec;
    const bool isDir = std::filesystem::is_directory(path, ec) && !ec;
    return DetectFileTypeFromName(path.filename().string(), isDir);
}

// Placeholder for implementation of the function to calculate directory size

std::optional<std::time_t> GetFileLastModTime(const std::filesystem::path& path) {
    try {
        const auto ftime = std::filesystem::last_write_time(path);

        const auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
            ftime - std::filesystem::file_time_type::clock::now()
            + std::chrono::system_clock::now()
        );

        return std::chrono::system_clock::to_time_t(sctp);
    } catch (const std::filesystem::filesystem_error&) {
        return std::nullopt;
    }
}

std::optional<std::time_t> GetFileCreationTime(const std::filesystem::path& path) {
    #ifdef __linux__
        struct statx stx{};
        int dirfd = AT_FDCWD;

        auto ret = syscall(
            SYS_statx,
            dirfd,
            path.c_str(),
            AT_SYMLINK_NOFOLLOW,
            STATX_BTIME,
            &stx
        );

        if (ret == 0 && (stx.stx_mask & STATX_BTIME))
            return stx.stx_btime.tv_sec;

        return std::nullopt;
    #else
        return std::nullopt;
    #endif
}
