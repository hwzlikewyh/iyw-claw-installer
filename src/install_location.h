#pragma once
#include "payload.h"
#include "windows_support.h"
#include <stdexcept>

namespace setup {
namespace location {
inline bool LocalDrive(const fs::path& path) {
    const auto name=path.root_name().wstring();
    if(!path.is_absolute()||name.size()!=2||name.back()!=L':')return false;
    const auto type=GetDriveTypeW(path.root_path().c_str());
    return type==DRIVE_FIXED||type==DRIVE_REMOVABLE||type==DRIVE_RAMDISK;
}

inline fs::path DirectoryTarget(const fs::path& path) {
    constexpr DWORD share=FILE_SHARE_READ|FILE_SHARE_WRITE|FILE_SHARE_DELETE;
    Handle directory(CreateFileW(path.c_str(),FILE_READ_ATTRIBUTES,share,nullptr,OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS,nullptr));
    if(directory.get()==INVALID_HANDLE_VALUE)
        throw std::runtime_error("无法打开安装位置，请确认链接目标存在且可以访问："+path.u8string());
    BY_HANDLE_FILE_INFORMATION info{};
    if(!GetFileInformationByHandle(directory.get(),&info)||!(info.dwFileAttributes&FILE_ATTRIBUTE_DIRECTORY))
        throw std::runtime_error("安装位置必须指向文件夹。");
    constexpr DWORD flags=FILE_NAME_NORMALIZED|VOLUME_NAME_DOS;
    const auto size=GetFinalPathNameByHandleW(directory.get(),nullptr,0,flags);
    if(!size)throw std::runtime_error("无法解析安装位置，请选择本机文件夹。");
    std::wstring text(size,L'\0');
    const auto length=GetFinalPathNameByHandleW(directory.get(),text.data(),size,flags);
    if(!length||length>=size)throw std::runtime_error("安装位置已变更，请重新选择。");
    text.resize(length);
    if(text.rfind(L"\\\\?\\",0)==0)text.erase(0,4);
    const fs::path resolved(text);
    if(!LocalDrive(resolved))throw std::runtime_error("安装链接需要指向本机磁盘中的文件夹。");
    return resolved;
}
}

// 只解析用户选择的安装根。固定真实位置后，部署、注册、回滚均不再沿原链接写入。
inline fs::path ResolveInstallLocation(const fs::path& requested) {
    if(!location::LocalDrive(requested))throw std::runtime_error("请选择本机磁盘中的安装位置。");
    auto existing=requested.lexically_normal();
    fs::path suffix;
    while(GetFileAttributesW(existing.c_str())==INVALID_FILE_ATTRIBUTES) {
        const auto error=GetLastError();
        if((error!=ERROR_PATH_NOT_FOUND&&error!=ERROR_FILE_NOT_FOUND)||existing==existing.root_path())
            throw std::runtime_error("无法访问安装位置："+existing.u8string()+"，win32_error="+std::to_string(error));
        const auto leaf=existing.filename();
        if(!leaf.empty())suffix=suffix.empty()?leaf:leaf/suffix;
        existing=existing.parent_path();
    }
    auto target=location::DirectoryTarget(existing);
    if(!suffix.empty())target/=suffix;
    if(target==target.root_path())throw std::runtime_error("安装位置不能指向磁盘根目录。");
    RequirePlainPath(target);
    return target;
}
}
