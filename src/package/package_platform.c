#include "../include/leno_package.h"
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#endif

PlatformType package_get_platform(void) {
#ifdef _WIN32
    /* 检测是否是 64 位 */
#if defined(_WIN64) || defined(__x86_64__) || defined(__amd64__) || defined(_M_AMD64)
    return PLATFORM_WINDOWS_X64;
#elif defined(_M_IX86) || defined(__i386__)
    return PLATFORM_WINDOWS_X86;
#else
    /* 运行时检测 */
    SYSTEM_INFO si;
    GetNativeSystemInfo(&si);
    if (si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 ||
        si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64) {
#ifdef _M_ARM64
        return PLATFORM_WINDOWS_X64;  /* ARM64 Windows 暂时归类为 x64 兼容 */
#else
        return PLATFORM_WINDOWS_X64;
#endif
    }
    return PLATFORM_WINDOWS_X86;
#endif

#elif defined(__APPLE__)
#if defined(__arm64__) || defined(__aarch64__)
    return PLATFORM_MACOS_ARM64;
#else
    return PLATFORM_MACOS_X64;
#endif

#elif defined(__linux__)
#if defined(__arm64__) || defined(__aarch64__)
    return PLATFORM_LINUX_ARM64;
#else
    return PLATFORM_LINUX_X64;
#endif

#else
    return PLATFORM_UNKNOWN;
#endif
}

const char* package_platform_name(PlatformType platform) {
    switch (platform) {
        case PLATFORM_WINDOWS_X64:  return "windows-x64";
        case PLATFORM_WINDOWS_X86:  return "windows-x86";
        case PLATFORM_LINUX_X64:    return "linux-x64";
        case PLATFORM_LINUX_ARM64:  return "linux-arm64";
        case PLATFORM_MACOS_X64:    return "macos-x64";
        case PLATFORM_MACOS_ARM64:  return "macos-arm64";
        default:                    return "unknown";
    }
}

const char* package_platform_dylib_ext(void) {
#ifdef _WIN32
    return ".dll";
#elif defined(__APPLE__)
    return ".dylib";
#else
    return ".so";
#endif
}

/* ============================================================================
 * ★ 2026-12-26：打包目标平台（`--pack-target=linux-x64` 等）解析与平台特征
 *   - 语法与 optimize_set_target 保持一致：os ∈ {windows, linux, macos}，arch ∈ {x64, arm64}
 *   - 跨平台打包只需要「目标平台描述」；macOS 等平台先走同一套接口（预留 VM 文件名）
 * ========================================================================== */
int package_parse_platform(const char* spec, PlatformType* out) {
    if (!spec || !spec[0] || !out) return -1;
    char tmp[32];
    if (strlen(spec) >= sizeof(tmp)) return -1;
    strcpy(tmp, spec);

    char* os_part = tmp;
    char* arch_part = NULL;
    char* dash = strchr(tmp, '-');
    if (dash) { *dash = '\0'; arch_part = dash + 1; }

    int is_win = 0, is_linux = 0;
    if (strcmp(os_part, "windows") == 0) is_win = 1;
    else if (strcmp(os_part, "linux") == 0) is_linux = 1;
    else if (strcmp(os_part, "macos") != 0) return -1;

    int is_arm = 0;
    int arch_given = 0;
    if (arch_part && arch_part[0]) {
        if (strcmp(arch_part, "x64") == 0) is_arm = 0;
        else if (strcmp(arch_part, "arm64") == 0) is_arm = 1;
        else return -1;
        arch_given = 1;
    }

    /* Windows 目前只定义/支持 x64；arm64 等未枚举出来的架构不静默降级 */
    if (is_win && is_arm) return -1;

    /* 默认架构：Windows/Linux 默认 x64（与仓库现有发行包一致）；
     * macOS 默认 arm64（GitHub Actions 的 macOS 构建与当前随仓 dylib 均为 arm64；
     * 需要 Intel 时显式写 --pack-target=macos-x64）。 */
    if (is_win)        *out = PLATFORM_WINDOWS_X64;
    else if (is_linux) *out = is_arm ? PLATFORM_LINUX_ARM64 : PLATFORM_LINUX_X64;
    else               *out = (is_arm || !arch_given) ? PLATFORM_MACOS_ARM64 : PLATFORM_MACOS_X64;
    return 0;
}

const char* package_platform_lib_key(PlatformType platform) {
    switch (platform) {
        case PLATFORM_WINDOWS_X64:
        case PLATFORM_WINDOWS_X86: return "win";
        case PLATFORM_LINUX_X64:
        case PLATFORM_LINUX_ARM64: return "linux";
        case PLATFORM_MACOS_X64:
        case PLATFORM_MACOS_ARM64: return "mac";
        default:                   return NULL;
    }
}

const char* package_platform_os_name(PlatformType platform) {
    switch (platform) {
        case PLATFORM_WINDOWS_X64:
        case PLATFORM_WINDOWS_X86: return "windows";
        case PLATFORM_LINUX_X64:
        case PLATFORM_LINUX_ARM64: return "linux";
        case PLATFORM_MACOS_X64:
        case PLATFORM_MACOS_ARM64: return "macos";
        default:                   return "";
    }
}

const char* package_pack_target_ext(PlatformType platform) {
    return package_platform_is_windows(platform) ? ".exe" : "";
}

int package_platform_is_windows(PlatformType platform) {
    return platform == PLATFORM_WINDOWS_X64 || platform == PLATFORM_WINDOWS_X86;
}
