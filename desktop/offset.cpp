// One-shot NVML P0 offsets. Invoked out of process, never by regular status polling.
#include <charconv>
#include <fstream>
#include <iostream>
#include <nvml.h>
#include <stdexcept>
#include <string_view>
#include <unistd.h>

namespace {
std::string readValue(const char *path) {
    std::string s;
    std::getline(std::ifstream(path), s);
    return s;
}
void check(nvmlReturn_t rc) {
    if (rc != NVML_SUCCESS)
        throw std::runtime_error(nvmlErrorString(rc));
}
struct Session {
    Session() { check(nvmlInit_v2()); }
    ~Session() { nvmlShutdown(); }
};
nvmlClockOffset_t query(nvmlDevice_t gpu, nvmlClockType_t type) {
    nvmlClockOffset_t info{};
    info.version = nvmlClockOffset_v1;
    info.type = type;
    info.pstate = NVML_PSTATE_0;
    check(nvmlDeviceGetClockOffsets(gpu, &info));
    return info;
}
int number(std::string_view s) {
    int n = 0;
    auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
    if (ec != std::errc{} || end != s.data() + s.size())
        throw std::runtime_error("无效偏移");
    return n;
}
void set(nvmlDevice_t gpu, nvmlClockOffset_t info, int mhz) {
    info.clockOffsetMHz = mhz;
    check(nvmlDeviceSetClockOffsets(gpu, &info));
    if (query(gpu, info.type).clockOffsetMHz != mhz)
        throw std::runtime_error("回读不符");
}
} // namespace
int main(int argc, char **argv) try {
    if (argc != 1 && argc != 4)
        throw std::runtime_error("用法：clevo-offset [core|memory 原值 目标值]");
    if (readValue("/sys/class/dmi/id/board_name") != "CV15S" ||
        readValue("/sys/class/dmi/id/sys_vendor") != "HASEE Computer")
        throw std::runtime_error("仅支持 CV15S");
    Session session;
    nvmlDevice_t gpu{};
    check(nvmlDeviceGetHandleByPciBusId_v2("0000:01:00.0", &gpu));
    char model[NVML_DEVICE_NAME_BUFFER_SIZE]{};
    check(nvmlDeviceGetName(gpu, model, sizeof model));
    if (std::string_view(model) != "NVIDIA GeForce RTX 4060 Laptop GPU")
        throw std::runtime_error("独显型号不匹配");
    auto core = query(gpu, NVML_CLOCK_GRAPHICS), memory = query(gpu, NVML_CLOCK_MEM);
    if (argc == 4) {
        std::string_view type = argv[1];
        if (geteuid() != 0 || (type != "core" && type != "memory"))
            throw std::runtime_error("需要授权或参数无效");
        auto &info = type == "core" ? core : memory;
        int old = number(argv[2]), target = number(argv[3]);
        if (info.clockOffsetMHz != old)
            throw std::runtime_error("偏移已由其他程序修改，请重新读取");
        if (target < 0 || target % 100 != 0 || target > (type == "core" ? 200 : 300) ||
            target < info.minClockOffsetMHz || target > info.maxClockOffsetMHz)
            throw std::runtime_error("目标超出面板范围");
        if (target) {
            const auto mode = readValue("/sys/kernel/cv15s_ec/profile");
            if ((mode != "1" && mode != "4") || readValue("/sys/class/power_supply/AC/online") != "1")
                throw std::runtime_error("仅接电且确认性能档时允许增加偏移");
        }
        try {
            set(gpu, info, target);
        } catch (const std::exception &e) {
            auto now = query(gpu, info.type);
            if (now.clockOffsetMHz == target && old != target)
                set(gpu, info, old);
            throw;
        }
        info.clockOffsetMHz = target;
    }
    std::cout << "{\"core\":" << core.clockOffsetMHz << ",\"memory\":" << memory.clockOffsetMHz
              << ",\"core_max\":" << core.maxClockOffsetMHz
              << ",\"memory_max\":" << memory.maxClockOffsetMHz << "}\n";
    return 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
}
