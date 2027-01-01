#include "env.h"
#include <algorithm>
#include <iostream>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#endif

namespace setup::env {
namespace {

constexpr std::size_t MaxFailureChars = 900;

std::optional<std::string> Option(const std::vector<std::string>& args, const std::string& name) {
    for (std::size_t index = 0; index + 1 < args.size(); ++index) {
        if (args[index] == name) return args[index + 1];
    }
    return std::nullopt;
}

// 按码点截断，避免把代理对切开后写出无效的 UTF-16。
std::string Utf16Le(const std::string& text) {
    std::size_t offset = 0, chars = 0;
    while (offset < text.size() && chars < MaxFailureChars) {
        const auto lead = static_cast<unsigned char>(text[offset]);
        offset += lead < 0x80 ? 1 : (lead >> 5) == 0x6 ? 2 : (lead >> 4) == 0xE ? 3 : 4;
        ++chars;
    }
    const auto clipped = text.substr(0, std::min(offset, text.size()));
#ifdef _WIN32
    const auto size = MultiByteToWideChar(CP_UTF8, 0, clipped.data(), static_cast<int>(clipped.size()), nullptr, 0);
    if (size <= 0) return {};
    std::wstring wide(static_cast<std::size_t>(size), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, clipped.data(), static_cast<int>(clipped.size()), wide.data(), size);
    std::string bytes;
    bytes.reserve(wide.size() * 2);
    for (const auto unit : wide) {
        bytes.push_back(static_cast<char>(unit & 0xff));
        bytes.push_back(static_cast<char>((unit >> 8) & 0xff));
    }
    return bytes;
#else
    return {};
#endif
}

// 安装与修复失败时留下现场记录；应用侧据此展示原因。
void WriteFailure(const std::vector<std::string>& args, const std::string& message) {
    const auto relevant = std::any_of(args.begin(), args.end(),
        [](const std::string& value) { return value == "install" || value == "repair"; });
    if (!relevant) return;
    try {
        const auto layout = Layout::Resolve();
        CreateDirectories(layout.logs);
        WriteFileBytes(layout.logs / "last-error.log", message);
#ifdef _WIN32
        const auto wide = Utf16Le(message);
        if (!wide.empty()) WriteFileBytes(layout.logs / "last-error.txt", wide);
#endif
    } catch (const std::exception&) {
        // 记录写入失败不改变退出码。
    }
}

int Dispatch(const std::vector<std::string>& args) {
    const std::vector<std::string> rest(args.begin() + 1, args.end());
    std::optional<fs::path> progressFile;
    if (const auto value = Option(rest, "--progress-file")) progressFile = fs::u8path(*value);
    progress::Configure(progressFile);
    const auto command = rest.empty() ? std::string("diagnose") : rest.front();
    const auto appVersion = Option(rest, "--app-version");
    const auto components = Option(rest, "--components");
    const auto expected = Option(rest, "--expected");
    if (command == "diagnose") return static_cast<int>(Diagnose());
    if (command == "check-updates" || command == "cache-update" || command == "apply-update" ||
        command == "install-computer-driver") {
        if (!appVersion) throw Error("", "--app-version is required");
        RunUpdates(*appVersion, command, components, expected);
        return 0;
    }
    if (command == "install") {
        const auto phase = Option(rest, "--phase");
        if (!phase) throw Error("", "--phase is required");
        if (*phase == "prepare") {
            if (!appVersion) throw Error("", "--app-version is required");
            Prepare(*appVersion);
            return 0;
        }
        if (*phase == "commit") {
            Commit(Option(rest, "--transaction-id"));
            return 0;
        }
        if (*phase == "recover") {
            const auto transaction = Option(rest, "--transaction-id");
            if (!transaction) throw Error("", "--transaction-id is required");
            RecoverTransaction(*transaction);
            return 0;
        }
        throw Error("", "unsupported install phase: " + *phase);
    }
    if (command == "repair") {
        auto version = appVersion ? *appVersion : CurrentPcVersion().value_or(std::string());
        if (version.empty()) throw Error("", "repair requires an installed environment or --app-version");
        std::optional<std::vector<std::string>> selection;
        if (components) {
            const auto parts = Split(*components, ',');
            for (const auto& id : parts) {
                try {
                    SafeSegment(id, "component");
                } catch (const std::exception&) {
                    throw Error("", "repair component selection is invalid");
                }
            }
            if (parts.empty()) throw Error("", "repair component selection is invalid");
            selection = parts;
        }
        Commit(PrepareRepair(version, selection));
        return 0;
    }
    if (command == "remove-computer-driver") {
        driver::Remove();
        return 0;
    }
    throw Error("", "unsupported command: " + command);
}

}

std::optional<int> RunCli(const std::vector<std::string>& args) {
    if (args.empty() || args.front() != "environment") return std::nullopt;
    try {
        return Dispatch(args);
    } catch (const std::exception& error) {
        const std::string message = error.what();
        std::cerr << "environment: " << message << std::endl;
        WriteFailure(args, message);
        return ExitCode(error);
    }
}

}
