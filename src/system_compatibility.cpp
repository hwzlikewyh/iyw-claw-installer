#include "release.h"
#include <array>
#include <limits>
#include <sstream>
#include <stdexcept>
#ifdef __APPLE__
#include <sys/sysctl.h>
#endif

namespace setup {
namespace {
std::array<unsigned,3> SystemVersion(const std::string& value) {
    std::array<unsigned,3> result{};
    std::istringstream stream(value); std::string part; std::size_t index=0;
    while(std::getline(stream,part,'.')) {
        if(index==result.size()||part.empty()||part.find_first_not_of("0123456789")!=std::string::npos)
            throw std::runtime_error("系统版本格式无效。");
        const auto number=std::stoull(part);
        if(number>std::numeric_limits<unsigned>::max())throw std::runtime_error("系统版本超出有效范围。");
        result[index++]=static_cast<unsigned>(number);
    }
    if(index<2||value.empty()||value.back()=='.')throw std::runtime_error("系统版本格式无效。");
    return result;
}
}
std::string CurrentOSVersion() {
#ifdef __APPLE__
    static const auto version=[] {
        char value[128]{};size_t size=sizeof(value);
        if(sysctlbyname("kern.osproductversion",value,&size,nullptr,0)||size==0||size>sizeof(value))
            throw std::runtime_error("无法识别 macOS 产品版本。");
        const std::string result(value);SystemVersion(result);return result;
    }();
    return version;
#else
    return {};
#endif
}
void RequireMacOS(const std::string& minimum) {
    const auto current=CurrentOSVersion();if(current.empty())return;
    const auto required=minimum.empty()?"13.5":minimum;
    if(SystemVersion(current)<SystemVersion(required))
        throw std::runtime_error("当前 macOS "+current+" 不满足此组件要求的 macOS "+required+"+。");
}
void RequireNodeOS(const std::string& version) {
    const auto major=version.substr(0,version.find('.'));
    RequireMacOS(major=="20"||major=="22"?"11.0":"13.5");
}
}
