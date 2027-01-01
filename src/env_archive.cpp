#include "env.h"
#include <archive.h>
#include <archive_entry.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <memory>
#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace setup::env {
namespace {

constexpr std::uint64_t MaxExpandedBytes = 8ULL * 1024 * MiB;

using Reader = std::unique_ptr<archive, decltype(&archive_read_free)>;

Reader OpenArchive(const fs::path& path, bool zip) {
    Reader reader(archive_read_new(), archive_read_free);
    if (zip) {
        archive_read_support_format_zip(reader.get());
    } else {
        archive_read_support_filter_gzip(reader.get());
        archive_read_support_format_tar(reader.get());
    }
    const auto opened =
#ifdef _WIN32
        archive_read_open_filename_w(reader.get(), path.c_str(), 256 * 1024);
#else
        archive_read_open_filename(reader.get(), path.c_str(), 256 * 1024);
#endif
    if (opened != ARCHIVE_OK) throw Error("INTEGRITY", "无法打开环境组件归档：" + path.u8string());
    return reader;
}

std::uint64_t CheckedExpanded(std::uint64_t current, std::uint64_t additional) {
    if (additional > MaxExpandedBytes || current > MaxExpandedBytes - additional)
        throw Error("", "环境组件解压体积超过上限");
    return current + additional;
}

// 与助手的 reject_unsafe_path 一致；Windows 额外拒绝反斜杠与当前目录段，避免自身拼接时越界。
std::string EntryPath(archive_entry* entry) {
    const auto* name = archive_entry_pathname_utf8(entry);
    if (!name || !*name) throw Error("", "归档条目路径为空或编码无效");
    const std::string raw(name);
    if (raw.front() == '/' || raw.find(':') != std::string::npos)
        throw Error("", "归档条目路径不安全：" + raw);
#ifdef _WIN32
    if (raw.find('\\') != std::string::npos) throw Error("", "归档条目路径不安全：" + raw);
#endif
    for (const auto& part : Split(raw, '/')) {
        if (part.empty()) continue;
        if (part == "..") throw Error("", "归档条目路径不安全：" + raw);
#ifdef _WIN32
        if (part == ".") throw Error("", "归档条目路径不安全：" + raw);
#endif
    }
    return raw;
}

void ValidateEntry(archive_entry* entry, const std::string& raw) {
    const auto type = archive_entry_filetype(entry);
    if (type != AE_IFREG && type != AE_IFDIR && type != AE_IFLNK)
        throw Error("", "归档包含特殊条目：" + raw);
    if (archive_entry_hardlink(entry)) throw Error("", "归档包含硬链接：" + raw);
    if (archive_entry_is_encrypted(entry)) throw Error("", "归档包含加密条目：" + raw);
    const auto size = archive_entry_size(entry);
    if (size < 0) throw Error("", "归档条目大小无效：" + raw);
}

std::uint64_t ScanTotal(const fs::path& path, bool zip) {
    auto reader = OpenArchive(path, zip);
    std::uint64_t total = 0;
    archive_entry* entry = nullptr;
    int status;
    while ((status = archive_read_next_header(reader.get(), &entry)) == ARCHIVE_OK) {
        const auto raw = EntryPath(entry);
        ValidateEntry(entry, raw);
        if (archive_entry_filetype(entry) == AE_IFREG)
            total = CheckedExpanded(total, static_cast<std::uint64_t>(archive_entry_size(entry)));
    }
    if (status != ARCHIVE_EOF) throw Error("INTEGRITY", "环境组件归档损坏：" + path.u8string());
    return total;
}

struct EntryPaths {
    const fs::path& destination;
    const fs::path& output;
};

void WriteEntry(archive* reader, archive_entry* entry, const EntryPaths& paths) {
    const auto& path = paths.output;
    CreateDirectories(path.parent_path());
    // Node.js 的深层目录下追加 UUID 会超过 MAX_PATH。在同一组件的根目录暂存，完成后原子移动。
    const auto temporary = paths.destination / fs::u8path(".iyw-extract-" + NewUuid(true) + ".part");
    std::string failure;
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        if (!output) {
#ifdef _WIN32
            unsigned long code = 0;
            _get_doserrno(&code);
            throw FileFailure("创建解压临时文件", temporary, static_cast<int>(code));
#else
            throw FileFailure("创建解压临时文件", temporary, errno);
#endif
        }
        std::vector<char> buffer(256 * 1024);
        std::uint64_t written = 0;
        const auto declared = static_cast<std::uint64_t>(archive_entry_size(entry));
        for (;;) {
            const auto count = archive_read_data(reader, buffer.data(), buffer.size());
            if (count < 0) {
                failure = "归档条目解压失败：" + path.u8string();
                break;
            }
            if (!count) break;
            written += static_cast<std::uint64_t>(count);
            if (written > declared) {
                failure = "归档条目超出声明大小：" + path.u8string();
                break;
            }
            output.write(buffer.data(), count);
            if (!output) {
                failure = "解压写入失败：" + path.u8string();
                break;
            }
        }
        output.flush();
        if (failure.empty() && (!output || written != declared))
            failure = "归档条目解压不完整：" + path.u8string();
    }
    if (!failure.empty()) {
        std::error_code ignored;
        fs::remove(temporary, ignored);
        throw Error("INTEGRITY", failure);
    }
#ifndef _WIN32
    const auto mode = archive_entry_perm(entry);
    if (mode) chmod(path.c_str(), static_cast<mode_t>(mode & 0777));
#endif
    // 解压流只能消费一次；关闭完整文件后仅重试就位操作，避免留下半写入的文件。
    RetryFile("发布解压文件", path, [&] { RenamePath(temporary, path); });
}

#ifndef _WIN32
void ValidateLinkTarget(const fs::path& root, const fs::path& link, const std::string& target) {
    if (!target.empty() && target.front() == '/') throw Error("", "归档链接目标为绝对路径");
    const auto parent = link.parent_path().lexically_relative(root);
    if (parent.empty() || *parent.begin() == "..") throw Error("", "归档链接位置超出组件目录");
    int depth = 0;
    for (const auto& part : parent) {
        if (part == ".") continue;
        if (part == "..") throw Error("", "归档链接位置超出组件目录");
        ++depth;
    }
    for (const auto& part : Split(target, '/')) {
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            if (depth <= 0) throw Error("", "归档链接目标越出组件目录");
            --depth;
            continue;
        }
        ++depth;
    }
}

void CreateLinks(const std::vector<std::pair<fs::path, std::string>>& links) {
    for (const auto& [link, target] : links) {
        CreateDirectories(link.parent_path());
        std::error_code error;
        fs::create_symlink(fs::u8path(target), link, error);
        if (error) throw FileFailure("创建归档符号链接", link, error.value());
    }
}
#endif

void UnpackArchive(const fs::path& path, const fs::path& destination, bool zip) {
    const auto total = ScanTotal(path, zip);
    RequireSpace(destination, total);
    auto reader = OpenArchive(path, zip);
    std::uint64_t expanded = 0;
    auto reported = std::chrono::steady_clock::now();
#ifndef _WIN32
    std::vector<std::pair<fs::path, std::string>> links;
#endif
    archive_entry* entry = nullptr;
    int status;
    while ((status = archive_read_next_header(reader.get(), &entry)) == ARCHIVE_OK) {
        const auto raw = EntryPath(entry);
        ValidateEntry(entry, raw);
        const auto output = destination / fs::u8path(raw);
        const auto type = archive_entry_filetype(entry);
        if (type == AE_IFDIR) {
            CreateDirectories(output);
            continue;
        }
        if (type == AE_IFLNK) {
            const auto* target = archive_entry_symlink(entry);
            if (!target || !*target) throw Error("", "归档链接缺少目标：" + raw);
#ifdef _WIN32
            throw Error("UNSUPPORTED", "Windows 不支持归档中的符号链接：" + raw);
#else
            ValidateLinkTarget(destination, output, target);
            links.emplace_back(output, std::string(target));
            continue;
#endif
        }
        expanded = CheckedExpanded(expanded, static_cast<std::uint64_t>(archive_entry_size(entry)));
        WriteEntry(reader.get(), entry, {destination, output});
        const auto now = std::chrono::steady_clock::now();
        if (now - reported >= std::chrono::milliseconds(500)) {
            progress::Extracted(expanded, total);
            reported = now;
        }
    }
    if (status != ARCHIVE_EOF) throw Error("INTEGRITY", "环境组件归档读取中断：" + path.u8string());
#ifndef _WIN32
    CreateLinks(links);
#endif
    progress::Extracted(expanded, total);
}

void UnpackBinary(const fs::path& archive, const fs::path& destination, const std::string& fileName) {
    if (fileName.empty() || fileName.size() > 255 || fileName == "." || fileName == ".." ||
        fileName.find_first_of("/\\:") != std::string::npos)
        throw Error("", "二进制制品文件名无效");
    const auto output = destination / fs::u8path(fileName);
    RequireSpace(destination, FileSize(archive));
    RetryFile("暂存二进制组件", output, [&] { CopyFileTo(archive, output); });
#ifndef _WIN32
    chmod(output.c_str(), 0755);
#endif
}

}

void Unpack(const fs::path& archive, const fs::path& destination, const std::string& kind, const std::string& fileName) {
    CreateDirectories(destination);
    if (kind == "binary") {
        UnpackBinary(archive, destination, fileName);
        return;
    }
    if (kind == "zip" || kind == "npm_runtime_bundle_zip" || kind == "uvx_runtime_bundle_zip") {
        UnpackArchive(archive, destination, true);
        return;
    }
    if (kind == "tar_gz" || kind == "npm_runtime_bundle_tar_gz" || kind == "uvx_runtime_bundle_tar_gz") {
        UnpackArchive(archive, destination, false);
        return;
    }
    if (kind == "tar_xz") {
        // 向导的 libarchive 未启用 LZMA；当前 Windows 发布不使用该包型。
        throw Error("UNSUPPORTED", "当前安装向导不支持 tar_xz 环境包：" + fileName);
    }
    throw Error("", "不支持的环境包类型：" + kind);
}

}
