// ============================================================================
// Leno 内置 TLS 模块（2026-12-31）
// ----------------------------------------------------------------------------
// 为什么有它：Leno 此前只有"明文 socket"（sockets）和"HTTPS 客户端"（LenoWeb 走 libcurl），
//   缺的是**通用 TLS 通道**——尤其是**服务端 TLS**（本地 HTTPS 代理 / MITM 必须自己终结 TLS：
//   浏览器直连 127.0.0.1:443 时没有 CONNECT 头，只能本机出示证书、解开 TLS，再转发上游）。
//   于是把 TLS 补进语言内置模块：`tls.client` / `tls.server` / `tls.peekSni` 等。
//
// 设计（为什么不新造对象类型）：
//   TLS 状态（SSL* + SSL_CTX*）挂在现有 ObjSocket 上（leno_value.h 的 tls_ssl / tls_ctx）。
//   包过 TLS 的 socket 之后，`sock.send / sock.recv / sock.close / sock.shutdown` 透明走
//   SSL_write / SSL_read / SSL_shutdown —— 调用方代码与明文 socket 完全一样
//   （Python 的 ssl.wrap_socket 同一思路）。sockets.c 只在入口多一次 `sock->tls_ssl` 判空。
//
// OpenSSL 是**运行期动态加载**的（LoadLibrary / dlopen + GetProcAddress / dlsym）：
//   · 编译时不链接 OpenSSL、不需要 openssl 头文件/导入库 ⇒ build.bat / build.sh 零改动依赖；
//   · 运行时按 环境变量 LENO_OPENSSL_DIR → exe 目录 → PATH → Git for Windows / msys64 常见位置
//     找 libssl-3-x64.dll / libcrypto-3-x64.dll（兼容 OpenSSL 3 / 1.1 的常见文件名）；
//   · 找不到时模块仍可 import：`tls.available()` 返回 false，调用 client/server 会报清晰错误。
//   这样单文件打包也不绑死 OpenSSL：目标机器有 Git for Windows（自带 DLL）或把 DLL 放 exe 旁就能用。
//
// API（全部是模块方法；返回 Socket 的是**同一个对象**，失败返回 null 并可用 tls.lastError() 看原因）：
//   tls.available() -> bool                  OpenSSL 是否加载成功
//   tls.version() -> string                  OpenSSL 版本串（未加载为 ""）
//   tls.client(sock, host, verify = true, caFile = "", timeoutMs = 10000) -> Socket|null
//                                            客户端握手；host 同时用于 SNI 与证书主机名校验
//   tls.server(sock, certPem, keyPem, timeoutMs = 10000) -> Socket|null
//                                            服务端握手（内存 PEM；**只取第一张证书** ⇒ 需要中间证书链用 serverFile）
//   tls.serverFile(sock, certFile, keyFile, timeoutMs = 10000) -> Socket|null
//                                            服务端握手（磁盘 PEM 文件，支持证书链）
//   tls.peekSni(sock, timeoutMs = 5000) -> string|null
//                                            **不消费数据**地窥探 ClientHello 里的 SNI：
//                                            返回小写域名 / ""（非 TLS 或没有 SNI）/ null（超时等）
//   tls.negotiated(sock) -> string           握手后协商出的协议版本（"TLSv1.3" 等）
//   tls.cipher(sock) -> string               协商出的密码套件名
//   tls.verifyResult(sock) -> int            客户端校验结果（0 = 通过；非 TLS 为 -1）
//   tls.isTls(sock) -> bool                  这个 socket 是否已包 TLS
//   tls.serverName(sock) -> string           握手后服务端看到的 SNI（没有为 ""）
//   tls.pending(sock) -> int                 已解密但还没被 recv 取走的字节数（>0 时不必再 select）
//   tls.aclient(sock, host, verify = true, caFile = "") -> Future
//                                            异步客户端握手（只能在 async 里；配合 sockets.aconnect）
//   tls.aserver(sock, certPem, keyPem) -> Future
//                                            异步服务端握手（只能在 async 里；配合 aaccept）
//   tls.lastError() -> string                本线程最近一次 TLS 失败原因
//
// 并发 / 超时语义（与 sockets.c 对齐）：
//   · 握手/收发内部一律"非阻塞 fd + select 等待"，所以 `timeoutMs` 与 `sock.set_timeout(ms)`
//     真能打断（阻塞在 SSL_read 里会永远等下去，见下面 tls_socket_recv 的说明）；
//   · 非阻塞 socket（`set_nonblocking(true)`）的 recv 在无数据时返回 null（与明文 recv 一致）；
//     ⚠ TLS 有自己的**解密缓冲**：如果应用用 `sockets.select()` 等可读再 recv，SSL 内部可能
//     已经缓存了解密后的数据而内核 fd 上暂时无字节（select 不醒）⇒ 2027-01-01 起
//     `sockets.select` 已感知（pending > 0 直接判可读），手动判断仍可用 `tls.pending(sock)`。
//   · **异步接口全支持**（2027-01-01）：已包 TLS 的 socket 可以 arecv（poll 里走 SSL_read）；
//     `tls.aclient / tls.aserver` 提供异步握手（await 得 Socket|null）。取消协程时句柄
//     由 sockets_cancel_async 释放。
//   · SSL_CTX 按连接创建、随 socket 释放（不做跨线程缓存 ⇒ 天然线程安全，OpenSSL 自身线程安全）。
//   · 各方法的 timeoutMs：> 0 为毫秒上限；<= 0 表示不限时。
// ============================================================================

#ifdef _WIN32
    // winsock2.h 必须在 windows.h 之前
    #ifndef FD_SETSIZE
        #define FD_SETSIZE 1024
    #endif
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <windows.h>
#else
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <unistd.h>
    #include <fcntl.h>
    #include <errno.h>
    #include <dlfcn.h>
    #include <time.h>
#endif

#include "include/native.h"
#include "include/leno_value.h"
#include "include/leno_tls.h"
#include "include/platform_thread.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <ctype.h>

// ============================================================================
// 平台小工具
// ============================================================================

#ifdef _WIN32
    #define TLS_WOULDBLOCK_ERR WSAEWOULDBLOCK
    #define TLS_TIMEOUT_ERR    WSAETIMEDOUT
    #define TLS_FD(fd)         ((SOCKET)(fd))
#else
    #define TLS_WOULDBLOCK_ERR EWOULDBLOCK
    #define TLS_TIMEOUT_ERR    ETIMEDOUT
    #define TLS_FD(fd)         ((int)(fd))
#endif

// OpenSSL 的 SSL_get_error 返回值（避免引入 openssl 头文件，按公开文档常量写死）
#define TLS_SSL_ERROR_SSL          1
#define TLS_SSL_ERROR_WANT_READ    2
#define TLS_SSL_ERROR_WANT_WRITE   3
#define TLS_SSL_ERROR_SYSCALL      5
#define TLS_SSL_ERROR_ZERO_RETURN  6

// SSL_ctrl 的命令号（OpenSSL 公开 ABI，宏展开用到的值）
#define TLS_CTRL_SET_TLSEXT_HOSTNAME 55   // SSL_CTRL_SET_TLSEXT_HOSTNAME
#define TLS_NAMETYPE_HOST_NAME       0    // TLSEXT_NAMETYPE_host_name
#define TLS_VERIFY_NONE              0
#define TLS_VERIFY_PEER              1
// ⚠ X509_FILETYPE_PEM 是 1、X509_FILETYPE_ASN1 是 2（曾误写 2 ⇒ PEM 文本被当 DER 解析，
//   报 "DECODER routines::unsupported / asn1 wrong tag"，新增的 serverFile 测试当场抓住）
#define TLS_FILETYPE_PEM             1

int64_t tls_now_ms(void) {
#ifdef _WIN32
    return (int64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000);
#endif
}

static void tls_sleep_ms(int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
#endif
}

static int tls_os_error(void) {
#ifdef _WIN32
    return (int)WSAGetLastError();
#else
    return errno;
#endif
}

// 非阻塞切换（tls.c 内部收发/握手用；sockets.c 的 TLS 异步注册也用 —— 见 leno_tls.h）
void tls_fd_set_nonblocking(socket_fd_t fd, int on) {
    if (fd == INVALID_SOCKET_FD) return;
#ifdef _WIN32
    u_long mode = on ? 1UL : 0UL;
    ioctlsocket(TLS_FD(fd), FIONBIO, &mode);
#else
    int flags = fcntl((int)fd, F_GETFL, 0);
    if (flags < 0) return;
    if (on) flags |= O_NONBLOCK;
    else    flags &= ~O_NONBLOCK;
    fcntl((int)fd, F_SETFL, flags);
#endif
}

// 等待 fd 就绪：want_write=0 等可读 / 1 等可写；deadline_ms < 0 表示无限等。
// 返回 1 就绪 / 0 超时 / -1 错误。
static int tls_fd_wait(socket_fd_t fd, int want_write, int64_t deadline_ms) {
    for (;;) {
        fd_set rfds, wfds, efds;
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        if (want_write) {
            FD_SET(TLS_FD(fd), &wfds);
        } else {
            FD_SET(TLS_FD(fd), &rfds);
        }
        FD_SET(TLS_FD(fd), &efds);

        struct timeval tv;
        struct timeval* ptv = NULL;
        if (deadline_ms >= 0) {
            int64_t rem = deadline_ms - tls_now_ms();
            if (rem < 0) rem = 0;
            tv.tv_sec = (long)(rem / 1000);
            tv.tv_usec = (long)((rem % 1000) * 1000);
            ptv = &tv;
        }
        int r = select((int)(fd + 1),
                       want_write ? NULL : &rfds,
                       want_write ? &wfds : NULL,
                       &efds, ptv);
        if (r > 0) return 1;
        if (r == 0) return 0;
#ifdef _WIN32
        if (WSAGetLastError() == WSAEINTR) continue;
#else
        if (errno == EINTR) continue;
#endif
        return -1;
    }
}

// 等待 fd 可读到截止时刻（deadline_ms < 0 = 无限）：1 就绪 / 0 超时 / -1 错误
int tls_fd_wait_deadline(socket_fd_t fd, int64_t deadline_ms) {
    return tls_fd_wait(fd, 0, deadline_ms);
}

// 取 socket 上已设置的收发超时（毫秒，0 = 未设置/无限等）。
// 用 SO_RCVTIMEO/SO_SNDTIMEO 而不是另加字段：`sock.set_timeout(ms)` 对明文与 TLS 同一口径。
static int tls_sock_timeout_ms(ObjSocket* sock, int for_read) {
    int opt = for_read ? SO_RCVTIMEO : SO_SNDTIMEO;
#ifdef _WIN32
    DWORD tv = 0;
    int len = sizeof(tv);
    if (getsockopt(TLS_FD(sock->fd), SOL_SOCKET, opt, (char*)&tv, &len) == 0) {
        return (int)tv;
    }
    return 0;
#else
    struct timeval tv;
    socklen_t len = sizeof(tv);
    if (getsockopt((int)sock->fd, SOL_SOCKET, opt, (char*)&tv, &len) == 0) {
        return (int)(tv.tv_sec * 1000 + tv.tv_usec / 1000);
    }
    return 0;
#endif
}

// ============================================================================
// 每线程最近错误
// ============================================================================

static THREAD_LOCAL char g_last_error[640];

static void tls_set_error(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(g_last_error, sizeof(g_last_error), fmt, ap);
    va_end(ap);
}

// ============================================================================
// OpenSSL 动态加载表
// ============================================================================

// 只用到的符号按类型声明（不引 openssl 头文件；全部按 OpenSSL 公开 C ABI）
typedef void*  (*tls_fn_method)(void);
typedef void*  (*tls_fn_ctx_new)(const void*);
typedef void   (*tls_fn_ctx_free)(void*);
typedef void   (*tls_fn_ctx_set_verify)(void*, int, void*);
typedef int    (*tls_fn_ctx_load_verify)(void*, const char*, const char*);
typedef int    (*tls_fn_ctx_int0)(void*);
typedef int    (*tls_fn_ctx_obj)(void*, void*);
typedef int    (*tls_fn_ctx_file)(void*, const char*);
typedef int    (*tls_fn_ctx_keyfile)(void*, const char*, int);
typedef int    (*tls_fn_ctx_check)(const void*);
typedef void*  (*tls_fn_ssl_new)(void*);
typedef void   (*tls_fn_ssl_free)(void*);
typedef int    (*tls_fn_ssl_set_fd)(void*, int);
typedef int    (*tls_fn_ssl_io0)(void*);
typedef int    (*tls_fn_ssl_read)(void*, void*, int);
typedef int    (*tls_fn_ssl_write)(void*, const void*, int);
typedef int    (*tls_fn_ssl_get_error)(const void*, int);
typedef long   (*tls_fn_ssl_ctrl)(void*, int, long, void*);
typedef long   (*tls_fn_ssl_get_long)(const void*);
typedef const char* (*tls_fn_ssl_get_str)(const void*);
typedef void*  (*tls_fn_ssl_get_ptr)(const void*);
typedef int    (*tls_fn_ssl_set1_host)(void*, const char*);
typedef int    (*tls_fn_ssl_pending)(const void*);
typedef const char* (*tls_fn_ssl_get_servername)(const void*, int);
typedef const char* (*tls_fn_cipher_name)(const void*);
typedef void*  (*tls_fn_bio_new_mem)(const void*, int);
typedef void   (*tls_fn_free1)(void*);
typedef void*  (*tls_fn_pem_read)(void*, void*, void*, void*);
typedef unsigned long (*tls_fn_err_get)(void);
typedef void   (*tls_fn_err_str)(unsigned long, char*, size_t);
typedef void   (*tls_fn_err_clear)(void);
typedef const char* (*tls_fn_version)(int);

static struct {
    int  loaded;                // 1 = 符号全部就位
    int  failed;                // 1 = 试过了、失败（不再重试）
    char init_err[320];
#ifdef _WIN32
    HMODULE h_crypto;
    HMODULE h_ssl;
#else
    void* h_crypto;
    void* h_ssl;
#endif
    // libssl
    tls_fn_method        TLS_client_method;
    tls_fn_method        TLS_server_method;
    tls_fn_ctx_new       SSL_CTX_new;
    tls_fn_ctx_free      SSL_CTX_free;
    tls_fn_ctx_set_verify SSL_CTX_set_verify;
    tls_fn_ctx_load_verify SSL_CTX_load_verify_locations;
    tls_fn_ctx_int0      SSL_CTX_set_default_verify_paths;
    tls_fn_ctx_obj       SSL_CTX_use_certificate;
    tls_fn_ctx_obj       SSL_CTX_use_PrivateKey;
    tls_fn_ctx_check     SSL_CTX_check_private_key;
    tls_fn_ctx_file      SSL_CTX_use_certificate_chain_file;
    tls_fn_ctx_keyfile   SSL_CTX_use_PrivateKey_file;
    tls_fn_ssl_new       SSL_new;
    tls_fn_ssl_free      SSL_free;
    tls_fn_ssl_set_fd    SSL_set_fd;
    tls_fn_ssl_io0       SSL_connect;
    tls_fn_ssl_io0       SSL_accept;
    tls_fn_ssl_read      SSL_read;
    tls_fn_ssl_write     SSL_write;
    tls_fn_ssl_io0       SSL_shutdown;
    tls_fn_ssl_get_error SSL_get_error;
    tls_fn_ssl_ctrl      SSL_ctrl;
    tls_fn_ssl_get_long  SSL_get_verify_result;
    tls_fn_ssl_get_str   SSL_get_version;
    tls_fn_ssl_get_ptr   SSL_get_current_cipher;
    tls_fn_cipher_name   SSL_CIPHER_get_name;
    tls_fn_ssl_set1_host SSL_set1_host;           // 可选（1.1+）
    tls_fn_ssl_pending   SSL_pending;             // 可选
    tls_fn_ssl_get_servername SSL_get_servername; // 可选（3.x 导出为函数）
    // libcrypto
    tls_fn_bio_new_mem   BIO_new_mem_buf;
    tls_fn_free1         BIO_free;
    tls_fn_pem_read      PEM_read_bio_X509;
    tls_fn_pem_read      PEM_read_bio_PrivateKey;
    tls_fn_free1         X509_free;
    tls_fn_free1         EVP_PKEY_free;
    tls_fn_err_get       ERR_get_error;
    tls_fn_err_str       ERR_error_string_n;
    tls_fn_err_clear     ERR_clear_error;         // 可选
    tls_fn_version       OpenSSL_version;
} g_ossl;

// 加载锁（多线程同时 import tls 时避免并发填表）
static PlatformMutex g_load_mutex;
static volatile int g_load_lock_state = 0;   // 0=未初始化 1=初始化中 2=可用

static void tls_load_lock(void) {
    if (__sync_bool_compare_and_swap(&g_load_lock_state, 0, 1)) {
        platform_mutex_init(&g_load_mutex);
        __sync_bool_compare_and_swap(&g_load_lock_state, 1, 2);
    } else {
        while (g_load_lock_state != 2) platform_thread_yield();
    }
    platform_mutex_lock(&g_load_mutex);
}

static void tls_load_unlock(void) {
    platform_mutex_unlock(&g_load_mutex);
}

static void* tls_sym(void* lib, const char* name) {
    if (!lib) return NULL;
#ifdef _WIN32
    return (void*)GetProcAddress((HMODULE)lib, name);
#else
    return dlsym(lib, name);
#endif
}

// 候选 DLL/SO 文件名（OpenSSL 3 优先，其次 1.1；Linux 用版本化 soname）
static const char* const k_ssl_names[] = {
#ifdef _WIN32
    "libssl-3-x64.dll", "libssl-3.dll",
    "libssl-1_1-x64.dll", "libssl-1_1.dll",
#else
    "libssl.so.3", "libssl.so.1.1", "libssl.so",
#endif
    NULL
};
static const char* const k_crypto_names[] = {
#ifdef _WIN32
    "libcrypto-3-x64.dll", "libcrypto-3.dll",
    "libcrypto-1_1-x64.dll", "libcrypto-1_1.dll",
#else
    "libcrypto.so.3", "libcrypto.so.1.1", "libcrypto.so",
#endif
    NULL
};

#ifdef _WIN32
static HMODULE tls_win_load(const char* dir, const char* dll) {
    char path[1024];
    if (!dir || dir[0] == '\0') return LoadLibraryA(dll);
    size_t dl = strlen(dir);
    size_t nl = strlen(dll);
    if (dl + 1 + nl + 1 >= sizeof(path)) return NULL;
    memcpy(path, dir, dl);
    path[dl] = '\\';
    memcpy(path + dl + 1, dll, nl + 1);
    // LOAD_WITH_ALTERED_SEARCH_PATH：依赖（libcrypto）优先在同目录找
    return LoadLibraryExA(path, NULL, LOAD_WITH_ALTERED_SEARCH_PATH);
}

static int tls_win_try_dir(const char* dir) {
    for (int i = 0; k_ssl_names[i] != NULL; i++) {
        HMODULE hc = tls_win_load(dir, k_crypto_names[i]);
        if (!hc) continue;
        HMODULE hs = tls_win_load(dir, k_ssl_names[i]);
        if (!hs) {
            FreeLibrary(hc);
            continue;
        }
        g_ossl.h_crypto = hc;
        g_ossl.h_ssl = hs;
        return 1;
    }
    return 0;
}

static int tls_try_load_libs(void) {
    // ① 显式目录：环境变量 LENO_OPENSSL_DIR
    const char* env_dir = getenv("LENO_OPENSSL_DIR");
    if (env_dir && env_dir[0] && tls_win_try_dir(env_dir)) return 1;

    // ② exe 所在目录及其常见子目录（单文件打包时把 DLL 放 exe 旁即可）
    char exe_path[1024];
    DWORD n = GetModuleFileNameA(NULL, exe_path, (DWORD)sizeof(exe_path));
    if (n > 0 && n < sizeof(exe_path)) {
        char* cut = strrchr(exe_path, '\\');
        if (cut) {
            *cut = '\0';
            char sub[1200];
            if (tls_win_try_dir(exe_path)) return 1;
            snprintf(sub, sizeof(sub), "%s\\bin", exe_path);
            if (tls_win_try_dir(sub)) return 1;
            snprintf(sub, sizeof(sub), "%s\\lib", exe_path);
            if (tls_win_try_dir(sub)) return 1;
            snprintf(sub, sizeof(sub), "%s\\openssl", exe_path);
            if (tls_win_try_dir(sub)) return 1;
            snprintf(sub, sizeof(sub), "%s\\openssl\\bin", exe_path);
            if (tls_win_try_dir(sub)) return 1;
        }
    }

    // ③ PATH 里的每个目录（Git for Windows 的 mingw64\bin 通常在这里）
    DWORD plen = GetEnvironmentVariableA("PATH", NULL, 0);
    if (plen > 1) {
        char* pathbuf = (char*)malloc((size_t)plen + 2);
        if (pathbuf) {
            if (GetEnvironmentVariableA("PATH", pathbuf, plen + 1) > 0) {
                char* p = pathbuf;
                while (*p) {
                    char* semi = strchr(p, ';');
                    if (semi) *semi = '\0';
                    // 去掉尾随反斜杠
                    size_t l = strlen(p);
                    while (l > 0 && (p[l - 1] == '\\' || p[l - 1] == '/')) p[--l] = '\0';
                    if (l > 0 && tls_win_try_dir(p)) {
                        free(pathbuf);
                        return 1;
                    }
                    if (!semi) break;
                    p = semi + 1;
                }
            }
            free(pathbuf);
        }
    }

    // ④ Git for Windows / msys64 的默认安装位置（PATH 里没有时兜底）
    static const char* const k_fixed_dirs[] = {
        "C:\\Program Files\\Git\\mingw64\\bin",
        "C:\\Program Files\\Git\\usr\\bin",
        "C:\\Program Files (x86)\\Git\\mingw64\\bin",
        "C:\\msys64\\mingw64\\bin",
        "C:\\msys64\\ucrt64\\bin",
        "C:\\msys64\\clang64\\bin",
        "C:\\Program Files\\OpenSSL-Win64\\bin",
        "C:\\OpenSSL-Win64\\bin",
        NULL
    };
    for (int i = 0; k_fixed_dirs[i]; i++) {
        if (tls_win_try_dir(k_fixed_dirs[i])) return 1;
    }
    const char* pf = getenv("ProgramFiles");
    if (pf && pf[0]) {
        char sub[1024];
        snprintf(sub, sizeof(sub), "%s\\Git\\mingw64\\bin", pf);
        if (tls_win_try_dir(sub)) return 1;
    }
    const char* lad = getenv("LOCALAPPDATA");
    if (lad && lad[0]) {
        char sub[1024];
        snprintf(sub, sizeof(sub), "%s\\Programs\\Git\\mingw64\\bin", lad);
        if (tls_win_try_dir(sub)) return 1;
    }

    // ⑤ 最后交给系统搜索（exe 目录 / System32 / PATH）
    return tls_win_try_dir("");
}
#else
static void* tls_posix_load(const char* dir, const char* name) {
    char path[1024];
    if (dir && dir[0]) {
        snprintf(path, sizeof(path), "%s/%s", dir, name);
    } else {
        snprintf(path, sizeof(path), "%s", name);
    }
    // RTLD_GLOBAL：libssl 里的 libcrypto 依赖按已加载的同名库解析
    return dlopen(path, RTLD_NOW | RTLD_GLOBAL);
}

static int tls_posix_try_dir(const char* dir) {
    for (int i = 0; k_ssl_names[i] != NULL; i++) {
        void* hc = tls_posix_load(dir, k_crypto_names[i]);
        if (!hc) continue;
        void* hs = tls_posix_load(dir, k_ssl_names[i]);
        if (!hs) {
            dlclose(hc);
            continue;
        }
        g_ossl.h_crypto = hc;
        g_ossl.h_ssl = hs;
        return 1;
    }
    return 0;
}

static int tls_try_load_libs(void) {
    const char* env_dir = getenv("LENO_OPENSSL_DIR");
    if (env_dir && env_dir[0] && tls_posix_try_dir(env_dir)) return 1;
    return tls_posix_try_dir("");
}
#endif

static int tls_resolve_symbols(void) {
    const char* missing = NULL;
#define TLS_SYM(dst, lib, name) do { \
        dst = (__typeof__(dst))tls_sym((lib), (name)); \
        if (!(dst)) { missing = (name); goto fail; } \
    } while (0)
    TLS_SYM(g_ossl.TLS_client_method, g_ossl.h_ssl, "TLS_client_method");
    TLS_SYM(g_ossl.TLS_server_method, g_ossl.h_ssl, "TLS_server_method");
    TLS_SYM(g_ossl.SSL_CTX_new, g_ossl.h_ssl, "SSL_CTX_new");
    TLS_SYM(g_ossl.SSL_CTX_free, g_ossl.h_ssl, "SSL_CTX_free");
    TLS_SYM(g_ossl.SSL_CTX_set_verify, g_ossl.h_ssl, "SSL_CTX_set_verify");
    TLS_SYM(g_ossl.SSL_CTX_load_verify_locations, g_ossl.h_ssl, "SSL_CTX_load_verify_locations");
    TLS_SYM(g_ossl.SSL_CTX_set_default_verify_paths, g_ossl.h_ssl, "SSL_CTX_set_default_verify_paths");
    TLS_SYM(g_ossl.SSL_CTX_use_certificate, g_ossl.h_ssl, "SSL_CTX_use_certificate");
    TLS_SYM(g_ossl.SSL_CTX_use_PrivateKey, g_ossl.h_ssl, "SSL_CTX_use_PrivateKey");
    TLS_SYM(g_ossl.SSL_CTX_check_private_key, g_ossl.h_ssl, "SSL_CTX_check_private_key");
    TLS_SYM(g_ossl.SSL_CTX_use_certificate_chain_file, g_ossl.h_ssl, "SSL_CTX_use_certificate_chain_file");
    TLS_SYM(g_ossl.SSL_CTX_use_PrivateKey_file, g_ossl.h_ssl, "SSL_CTX_use_PrivateKey_file");
    TLS_SYM(g_ossl.SSL_new, g_ossl.h_ssl, "SSL_new");
    TLS_SYM(g_ossl.SSL_free, g_ossl.h_ssl, "SSL_free");
    TLS_SYM(g_ossl.SSL_set_fd, g_ossl.h_ssl, "SSL_set_fd");
    TLS_SYM(g_ossl.SSL_connect, g_ossl.h_ssl, "SSL_connect");
    TLS_SYM(g_ossl.SSL_accept, g_ossl.h_ssl, "SSL_accept");
    TLS_SYM(g_ossl.SSL_read, g_ossl.h_ssl, "SSL_read");
    TLS_SYM(g_ossl.SSL_write, g_ossl.h_ssl, "SSL_write");
    TLS_SYM(g_ossl.SSL_shutdown, g_ossl.h_ssl, "SSL_shutdown");
    TLS_SYM(g_ossl.SSL_get_error, g_ossl.h_ssl, "SSL_get_error");
    TLS_SYM(g_ossl.SSL_ctrl, g_ossl.h_ssl, "SSL_ctrl");
    TLS_SYM(g_ossl.SSL_get_verify_result, g_ossl.h_ssl, "SSL_get_verify_result");
    TLS_SYM(g_ossl.SSL_get_version, g_ossl.h_ssl, "SSL_get_version");
    TLS_SYM(g_ossl.SSL_get_current_cipher, g_ossl.h_ssl, "SSL_get_current_cipher");
    TLS_SYM(g_ossl.SSL_CIPHER_get_name, g_ossl.h_ssl, "SSL_CIPHER_get_name");
    TLS_SYM(g_ossl.BIO_new_mem_buf, g_ossl.h_crypto, "BIO_new_mem_buf");
    TLS_SYM(g_ossl.BIO_free, g_ossl.h_crypto, "BIO_free");
    TLS_SYM(g_ossl.PEM_read_bio_X509, g_ossl.h_crypto, "PEM_read_bio_X509");
    TLS_SYM(g_ossl.PEM_read_bio_PrivateKey, g_ossl.h_crypto, "PEM_read_bio_PrivateKey");
    TLS_SYM(g_ossl.X509_free, g_ossl.h_crypto, "X509_free");
    TLS_SYM(g_ossl.EVP_PKEY_free, g_ossl.h_crypto, "EVP_PKEY_free");
    TLS_SYM(g_ossl.ERR_get_error, g_ossl.h_crypto, "ERR_get_error");
    TLS_SYM(g_ossl.ERR_error_string_n, g_ossl.h_crypto, "ERR_error_string_n");
    TLS_SYM(g_ossl.OpenSSL_version, g_ossl.h_crypto, "OpenSSL_version");
#undef TLS_SYM
    // 可选符号（缺了不影响主流程）
    g_ossl.SSL_set1_host = (__typeof__(g_ossl.SSL_set1_host))tls_sym(g_ossl.h_ssl, "SSL_set1_host");
    g_ossl.SSL_pending = (__typeof__(g_ossl.SSL_pending))tls_sym(g_ossl.h_ssl, "SSL_pending");
    g_ossl.SSL_get_servername = (__typeof__(g_ossl.SSL_get_servername))tls_sym(g_ossl.h_ssl, "SSL_get_servername");
    g_ossl.ERR_clear_error = (__typeof__(g_ossl.ERR_clear_error))tls_sym(g_ossl.h_crypto, "ERR_clear_error");
    return 1;
fail:
    snprintf(g_ossl.init_err, sizeof(g_ossl.init_err), "OpenSSL 动态库缺少符号: %s", missing);
    return 0;
}

static int tls_ensure_loaded(void) {
    if (g_ossl.loaded) return 1;
    if (g_ossl.failed) return 0;
    tls_load_lock();
    if (!g_ossl.loaded && !g_ossl.failed) {
        if (!tls_try_load_libs()) {
            snprintf(g_ossl.init_err, sizeof(g_ossl.init_err),
                     "TLS 不可用：找不到 OpenSSL 动态库（libssl-3/libcrypto-3 等）——"
                     "请设置环境变量 LENO_OPENSSL_DIR，或把 DLL 放到 exe 目录/安装 Git for Windows");
            g_ossl.failed = 1;
        } else if (!tls_resolve_symbols()) {
            g_ossl.failed = 1;
        } else {
            g_ossl.loaded = 1;
        }
    }
    tls_load_unlock();
    return g_ossl.loaded;
}

// 把 OpenSSL 错误栈顶的错误拼到最近错误信息里
static void tls_set_ssl_error(const char* what) {
    char ebuf[256];
    ebuf[0] = '\0';
    if (g_ossl.loaded && g_ossl.ERR_get_error && g_ossl.ERR_error_string_n) {
        unsigned long e = g_ossl.ERR_get_error();
        if (e != 0) {
            g_ossl.ERR_error_string_n(e, ebuf, sizeof(ebuf));
            // 抽干剩余错误，避免污染下一次调用
            unsigned long n;
            int guard = 0;
            while ((n = g_ossl.ERR_get_error()) != 0 && guard < 32) guard++;
        }
    }
    if (ebuf[0]) tls_set_error("%s: %s", what, ebuf);
    else         tls_set_error("%s", what);
}

// ============================================================================
// socket 上的 TLS 收发 / 关闭（sockets.c 转过来）
// ============================================================================

// 握手失败的原因分类（阻塞 tls_do_handshake 与异步 tls_poll_handshake 共用）
static void tls_handshake_fail_msg(void* ssl) {
    int e = g_ossl.SSL_get_error(ssl, -1);
    if (e == TLS_SSL_ERROR_ZERO_RETURN) {
        tls_set_error("TLS 握手失败：对端关闭了连接");
    } else if (e == TLS_SSL_ERROR_SYSCALL) {
        tls_set_error("TLS 握手失败：连接被对端重置或已关闭（I/O 错误）");
    } else {
        long vr = g_ossl.SSL_get_verify_result(ssl);
        if (vr != 0) {
            char ebuf[256];
            ebuf[0] = '\0';
            if (g_ossl.ERR_get_error && g_ossl.ERR_error_string_n) {
                unsigned long ee = g_ossl.ERR_get_error();
                if (ee != 0) g_ossl.ERR_error_string_n(ee, ebuf, sizeof(ebuf));
            }
            tls_set_error("TLS 证书校验失败（OpenSSL 校验码 %ld）%s%s",
                          vr, ebuf[0] ? ": " : "", ebuf);
        } else {
            tls_set_ssl_error("TLS 握手失败");
        }
    }
}

// 握手（SSL_connect / SSL_accept）内部一律非阻塞 + select 等，超时才能真正打断
static int tls_do_handshake(ObjSocket* sock, int is_server, int timeout_ms) {
    void* ssl = sock->tls_ssl;
    socket_fd_t fd = sock->fd;
    sock->last_error = 0;
    tls_fd_set_nonblocking(fd, 1);
    int64_t deadline = timeout_ms > 0 ? tls_now_ms() + timeout_ms : -1;
    int ok = 0;
    for (;;) {
        int r = is_server ? g_ossl.SSL_accept(ssl) : g_ossl.SSL_connect(ssl);
        if (r == 1) {
            ok = 1;
            break;
        }
        int e = g_ossl.SSL_get_error(ssl, r);
        int want_write;
        if (e == TLS_SSL_ERROR_WANT_READ) {
            want_write = 0;
        } else if (e == TLS_SSL_ERROR_WANT_WRITE) {
            want_write = 1;
        } else {
            tls_handshake_fail_msg(ssl);
            break;
        }
        int w = tls_fd_wait(fd, want_write, deadline);
        if (w == 1) continue;
        if (w == 0) {
            sock->last_error = TLS_TIMEOUT_ERR;
            tls_set_error("TLS 握手超时（%d ms）", timeout_ms);
        } else {
            sock->last_error = tls_os_error();
            tls_set_error("TLS 握手等待失败（select 错误 %d）", tls_os_error());
        }
        break;
    }
    // 恢复 fd 的物理阻塞模式与 Leno 层的标志一致（TLS 收发入口会再次切成非阻塞）
    tls_fd_set_nonblocking(fd, sock->is_nonblocking ? 1 : 0);
    if (!ok && sock->last_error == 0) sock->last_error = 1;
    return ok;
}

// 释放 SSL / SSL_CTX（不碰 fd；close 与 GC 回收共用）
void tls_socket_free_handles(void* ssl, void* ctx) {
    if (!g_ossl.loaded) return;
    if (ssl) g_ossl.SSL_free((void*)ssl);
    if (ctx) g_ossl.SSL_CTX_free((void*)ctx);
}

void tls_socket_close(ObjSocket* sock) {
    if (!sock) return;
    if (sock->tls_ssl && g_ossl.loaded) {
        socket_fd_t fd = sock->fd;
        if (fd != INVALID_SOCKET_FD) {
            // best-effort 发 close_notify：非阻塞发一次，不等对端回复（超时也不卡 close）
            tls_fd_set_nonblocking(fd, 1);
            g_ossl.SSL_shutdown(sock->tls_ssl);
        }
    }
    tls_socket_free_handles(sock->tls_ssl, sock->tls_ctx);
    sock->tls_ssl = NULL;
    sock->tls_ctx = NULL;
}

void tls_socket_shutdown(ObjSocket* sock, int how) {
    (void)how;
    if (!sock || !sock->tls_ssl || !g_ossl.loaded) return;
    // 临时切非阻塞再发 close_notify：阻塞 fd 上对端不收时 SSL_shutdown 可能卡住
    socket_fd_t fd = sock->fd;
    if (fd != INVALID_SOCKET_FD) tls_fd_set_nonblocking(fd, 1);
    g_ossl.SSL_shutdown(sock->tls_ssl);
    if (fd != INVALID_SOCKET_FD) tls_fd_set_nonblocking(fd, sock->is_nonblocking ? 1 : 0);
}

// sock.send 的 TLS 分支：返回 bool，语义与明文 send 一致（发完返回 true）
//   timeout_ms > 0 = 本次调用的显式超时；<= 0 = 用 socket 上的 SO_SNDTIMEO（0 = 不限时）
Value tls_socket_send(ObjSocket* sock, ObjString* data, int timeout_ms) {
    if (!g_ossl.loaded || !sock || !sock->tls_ssl || !data) return val_bool(false);
    socket_fd_t fd = sock->fd;
    if (fd == INVALID_SOCKET_FD) return val_bool(false);
    int len = (int)data->len;
    if (len <= 0) return val_bool(true);

    void* ssl = sock->tls_ssl;
    tls_fd_set_nonblocking(fd, 1);
    int nonblock = sock->is_nonblocking;
    if (timeout_ms <= 0) {
        timeout_ms = tls_sock_timeout_ms(sock, 0);
    }
    int64_t deadline = timeout_ms > 0 ? tls_now_ms() + timeout_ms : -1;
    int total = 0;
    int ok = 1;
    int spins = 0;
    while (total < len) {
        int n = g_ossl.SSL_write(ssl, data->chars + total, len - total);
        if (n > 0) {
            total += n;
            continue;
        }
        int e = g_ossl.SSL_get_error(ssl, n);
        if (e == TLS_SSL_ERROR_WANT_READ || e == TLS_SSL_ERROR_WANT_WRITE) {
            if (nonblock) {
                // 与明文非阻塞 send 同口径：有限自旋重试（给别的线程让路）
                spins++;
                if (spins > 100000) {
                    ok = 0;
                    sock->last_error = TLS_WOULDBLOCK_ERR;
                    tls_set_error("TLS 发送失败：非阻塞 socket 持续不可写");
                    break;
                }
                platform_thread_yield();
                continue;
            }
            int w = tls_fd_wait(fd, e == TLS_SSL_ERROR_WANT_WRITE, deadline);
            if (w == 1) continue;
            ok = 0;
            if (w == 0) {
                sock->last_error = TLS_TIMEOUT_ERR;
                tls_set_error("TLS 发送超时");
            } else {
                sock->last_error = 1;
                tls_set_error("TLS 发送等待失败（select 错误 %d）", tls_os_error());
            }
            break;
        }
        ok = 0;
        sock->last_error = 1;
        tls_set_ssl_error("TLS 发送失败");
        break;
    }
    tls_fd_set_nonblocking(fd, nonblock ? 1 : 0);
    return val_bool(ok);
}

// sock.recv 的 TLS 分支：返回 string|null（对端关闭 / 超时 / 非阻塞无数据都给 null，同明文 recv）
//   timeout_ms > 0 = 本次调用的显式超时；<= 0 = 用 socket 上的 SO_RCVTIMEO（0 = 不限时）
Value tls_socket_recv(ObjSocket* sock, int max_bytes, int timeout_ms) {
    if (!g_ossl.loaded || !sock || !sock->tls_ssl) return val_null();
    socket_fd_t fd = sock->fd;
    if (fd == INVALID_SOCKET_FD) return val_null();
    if (max_bytes <= 0) return val_null();

    char* buffer = (char*)malloc((size_t)max_bytes + 1);
    if (!buffer) return val_null();

    void* ssl = sock->tls_ssl;
    tls_fd_set_nonblocking(fd, 1);
    int nonblock = sock->is_nonblocking;
    if (timeout_ms <= 0) {
        timeout_ms = tls_sock_timeout_ms(sock, 1);
    }
    int64_t deadline = timeout_ms > 0 ? tls_now_ms() + timeout_ms : -1;
    ObjString* result = NULL;

    for (;;) {
        int n = g_ossl.SSL_read(ssl, buffer, max_bytes);
        if (n > 0) {
            result = str_copy(buffer, n);
            break;
        }
        int e = g_ossl.SSL_get_error(ssl, n);
        if (e == TLS_SSL_ERROR_WANT_READ || e == TLS_SSL_ERROR_WANT_WRITE) {
            if (nonblock) break;   // 非阻塞：无数据 ⇒ null（同明文 recv）
            int w = tls_fd_wait(fd, e == TLS_SSL_ERROR_WANT_WRITE, deadline);
            if (w == 1) continue;
            if (w == 0) {
                sock->last_error = TLS_TIMEOUT_ERR;
                tls_set_error("TLS 读取超时");
            } else {
                sock->last_error = 1;
                tls_set_error("TLS 读取等待失败（select 错误 %d）", tls_os_error());
            }
            break;
        }
        if (e == TLS_SSL_ERROR_ZERO_RETURN) break;   // 对端发了 close_notify ⇒ EOF
        if (e == TLS_SSL_ERROR_SYSCALL) {
            // n==0 且无系统错误：对端未发 close_notify 直接关了 TCP（很常见）⇒ 仍按 EOF 处理
            if (n == 0) break;
            sock->last_error = tls_os_error();
            tls_set_ssl_error("TLS 读取错误");
            break;
        }
        sock->last_error = 1;
        tls_set_ssl_error("TLS 读取错误");
        break;
    }

    tls_fd_set_nonblocking(fd, nonblock ? 1 : 0);
    free(buffer);
    return result ? val_obj((Object*)result) : val_null();
}

// ============================================================================
// ClientHello SNI 窥探（不消费数据：MSG_PEEK）
// ----------------------------------------------------------------------------
// MITM 的第一步：浏览器/curl 连上本机 443 后先发 ClientHello，我们要在**选证书之前**
// 知道它要访问哪个域名 ⇒ 用 MSG_PEEK 把已到达的字节看一眼、解析 SNI，数据仍留在内核缓冲，
// 随后 `tls.server` 照常从 ClientHello 开始握手（GHX 的 parse_client_hello 同一手法）。
// 纯字节解析，不依赖 OpenSSL。
// ============================================================================

#define TLS_PEEK_PAYLOAD_CAP 16384        // 所有握手记录拼起来的上限
#define TLS_PEEK_WIRE_CAP    (16384 + 5 * 16)  // 线上字节上限（含记录头）

// 返回值：0 = 需要更多字节；1 = 非 TLS / 无 SNI（返回 ""）；2 = 找到 SNI（写入 out）
static int tls_parse_client_hello_peek(const unsigned char* wire, int n,
                                       unsigned char* payload, int* out_plen,
                                       char* out, size_t out_size) {
    if (n <= 0) return 0;
    if (wire[0] != 0x16) return 1;                    // 不是 TLS 握手记录（明文 HTTP 等）
    if (n >= 2 && wire[1] != 0x03) return 1;          // TLS 记录版本必须是 3.x
    if (n < 5) return 0;

    int pos = 0;
    int plen = 0;
    while (pos + 5 <= n) {
        if (wire[pos] != 0x16 || wire[pos + 1] != 0x03) {
            if (plen == 0) return 1;                  // 首条记录就不是 TLS 握手
            break;
        }
        int rl = ((int)wire[pos + 3] << 8) | (int)wire[pos + 4];
        if (rl <= 0 || rl > 16384 + 2048) return 1;   // 记录长度异常
        if (pos + 5 + rl > n) {
            // 这条记录还没收全
            if (n >= TLS_PEEK_WIRE_CAP) return 1;
            break;
        }
        if (plen + rl > TLS_PEEK_PAYLOAD_CAP) return 1;
        memcpy(payload + plen, wire + pos + 5, (size_t)rl);
        plen += rl;
        pos += 5 + rl;
    }
    *out_plen = plen;
    if (plen < 4) return 0;
    if (payload[0] != 0x01) return 1;                 // 不是 ClientHello
    long hs_len = ((long)payload[1] << 16) | ((long)payload[2] << 8) | (long)payload[3];
    if (hs_len <= 0 || hs_len > TLS_PEEK_PAYLOAD_CAP) return 1;
    if (plen < 4 + hs_len) return 0;                  // ClientHello 还没收全

    int end = (int)(4 + hs_len);
    int p = 4;
    if (p + 2 + 32 > end) return 1;
    p += 2 + 32;                                      // client_version + random
    if (p + 1 > end) return 1;
    int sid = payload[p];
    p += 1 + sid;                                     // session_id
    if (p + 2 > end) return 1;
    int cs = ((int)payload[p] << 8) | (int)payload[p + 1];
    p += 2 + cs;                                      // cipher_suites
    if (p + 1 > end) return 1;
    int cm = payload[p];
    p += 1 + cm;                                      // compression_methods
    if (p + 2 > end) return 1;
    int ext_len = ((int)payload[p] << 8) | (int)payload[p + 1];
    p += 2;
    int ext_end = p + ext_len;
    if (ext_end > end) ext_end = end;
    while (p + 4 <= ext_end) {
        int etype = ((int)payload[p] << 8) | (int)payload[p + 1];
        int elen = ((int)payload[p + 2] << 8) | (int)payload[p + 3];
        p += 4;
        if (p + elen > ext_end) break;
        if (etype == 0 && elen >= 2) {                // server_name 扩展
            int list_len = ((int)payload[p] << 8) | (int)payload[p + 1];
            int q = p + 2;
            int qend = q + list_len;
            if (qend > p + elen) qend = p + elen;
            while (q + 3 <= qend) {
                int ntype = payload[q];
                int nlen = ((int)payload[q + 1] << 8) | (int)payload[q + 2];
                q += 3;
                if (q + nlen > qend) break;
                if (ntype == 0 && nlen > 0) {
                    size_t cpy = (size_t)nlen;
                    if (cpy >= out_size) cpy = out_size - 1;
                    for (size_t i = 0; i < cpy; i++) {
                        out[i] = (char)tolower((unsigned char)payload[q + (int)i]);
                    }
                    out[cpy] = '\0';
                    return 2;
                }
                q += nlen;
            }
        }
        p += elen;
    }
    return 1;                                         // ClientHello 里没有 SNI
}

// ============================================================================
// 模块方法实现
// ============================================================================

static int tls_arg_is_socket(Value v, ObjSocket** out) {
    if (!val_is_obj(v) || val_as_obj(v)->type != OBJ_SOCKET) return 0;
    *out = (ObjSocket*)val_as_obj(v);
    return 1;
}

static const char* tls_arg_string(Value v) {
    if (!val_is_obj(v) || val_as_obj(v)->type != OBJ_STRING) return NULL;
    return ((ObjString*)val_as_obj(v))->chars;
}

static int tls_arg_bool(Value v, int fallback) {
    if (val_is_bool(v)) return val_as_bool(v) ? 1 : 0;
    if (val_is_int(v)) return val_as_int(v) != 0;
    return fallback;
}

// 可选整数参数：类型不对时用默认值，而不是 val_as_int 的静默 0（0 在这套 API 里意味着
//   "不限时" ⇒ 传错类型会变成永久阻塞，必须防住）
static int tls_arg_int(Value v, int fallback) {
    if (!val_is_int(v)) return fallback;
    int64_t x = val_as_int(v);
    if (x > 0x7fffffffLL) x = 0x7fffffffLL;
    if (x < -0x7fffffffLL) x = -0x7fffffffLL;
    return (int)x;
}

// SSL_new + 绑定 fd + 挂到 socket 上 + 握手；失败时清干净并返回 null
static Value tls_attach_and_handshake(ObjSocket* sock, void* ctx, int is_server, int timeout_ms) {
    void* ssl = g_ossl.SSL_new(ctx);
    if (!ssl) {
        tls_set_ssl_error("SSL_new 失败");
        g_ossl.SSL_CTX_free(ctx);
        return val_null();
    }
    if (g_ossl.ERR_clear_error) g_ossl.ERR_clear_error();
    g_ossl.SSL_set_fd(ssl, (int)sock->fd);
    sock->tls_ssl = ssl;
    sock->tls_ctx = ctx;
    if (!tls_do_handshake(sock, is_server, timeout_ms)) {
        tls_socket_free_handles(ssl, ctx);
        sock->tls_ssl = NULL;
        sock->tls_ctx = NULL;
        return val_null();
    }
    sock->last_error = 0;
    if (g_ossl.ERR_clear_error) g_ossl.ERR_clear_error();
    return val_obj((Object*)sock);
}

// 客户端 SSL_CTX（verify / caFile 口径；失败返回 NULL 并写 lastError）
static void* tls_client_make_ctx(int verify, const char* ca_file) {
    void* ctx = g_ossl.SSL_CTX_new(g_ossl.TLS_client_method());
    if (!ctx) {
        tls_set_ssl_error("SSL_CTX_new 失败");
        return NULL;
    }
    g_ossl.SSL_CTX_set_verify(ctx, verify ? TLS_VERIFY_PEER : TLS_VERIFY_NONE, NULL);
    if (verify) {
        if (ca_file) {
            if (g_ossl.SSL_CTX_load_verify_locations(ctx, ca_file, NULL) != 1) {
                tls_set_ssl_error("加载 CA 文件失败");
                g_ossl.SSL_CTX_free(ctx);
                return NULL;
            }
        } else if (g_ossl.SSL_CTX_set_default_verify_paths(ctx) != 1) {
            tls_set_error("没有可用的系统 CA 证书路径（请传 caFile，或 verify=false）");
            g_ossl.SSL_CTX_free(ctx);
            return NULL;
        }
    }
    return ctx;
}

// 服务端 SSL_CTX（内存 PEM，单张叶证书；失败返回 NULL 并写 lastError）
static void* tls_server_ctx_from_pem(const char* cert_pem, const char* key_pem) {
    void* ctx = g_ossl.SSL_CTX_new(g_ossl.TLS_server_method());
    if (!ctx) {
        tls_set_ssl_error("SSL_CTX_new 失败");
        return NULL;
    }
    void* bio = g_ossl.BIO_new_mem_buf(cert_pem, (int)strlen(cert_pem));
    if (!bio) {
        tls_set_ssl_error("BIO_new_mem_buf 失败");
        g_ossl.SSL_CTX_free(ctx);
        return NULL;
    }
    void* x509 = g_ossl.PEM_read_bio_X509(bio, NULL, NULL, NULL);
    g_ossl.BIO_free(bio);
    if (!x509) {
        tls_set_ssl_error("证书 PEM 解析失败");
        g_ossl.SSL_CTX_free(ctx);
        return NULL;
    }
    int rc = g_ossl.SSL_CTX_use_certificate(ctx, x509);
    g_ossl.X509_free(x509);
    if (rc != 1) {
        tls_set_ssl_error("设置证书失败");
        g_ossl.SSL_CTX_free(ctx);
        return NULL;
    }
    bio = g_ossl.BIO_new_mem_buf(key_pem, (int)strlen(key_pem));
    if (!bio) {
        tls_set_ssl_error("BIO_new_mem_buf 失败");
        g_ossl.SSL_CTX_free(ctx);
        return NULL;
    }
    void* pkey = g_ossl.PEM_read_bio_PrivateKey(bio, NULL, NULL, NULL);
    g_ossl.BIO_free(bio);
    if (!pkey) {
        tls_set_ssl_error("私钥 PEM 解析失败");
        g_ossl.SSL_CTX_free(ctx);
        return NULL;
    }
    rc = g_ossl.SSL_CTX_use_PrivateKey(ctx, pkey);
    g_ossl.EVP_PKEY_free(pkey);
    if (rc != 1) {
        tls_set_ssl_error("设置私钥失败");
        g_ossl.SSL_CTX_free(ctx);
        return NULL;
    }
    if (g_ossl.SSL_CTX_check_private_key(ctx) != 1) {
        tls_set_ssl_error("证书与私钥不匹配");
        g_ossl.SSL_CTX_free(ctx);
        return NULL;
    }
    return ctx;
}

// 服务端 SSL_CTX（磁盘文件，支持证书链；失败返回 NULL 并写 lastError）
static void* tls_server_ctx_from_files(const char* cert_file, const char* key_file) {
    void* ctx = g_ossl.SSL_CTX_new(g_ossl.TLS_server_method());
    if (!ctx) {
        tls_set_ssl_error("SSL_CTX_new 失败");
        return NULL;
    }
    if (g_ossl.SSL_CTX_use_certificate_chain_file(ctx, cert_file) != 1) {
        tls_set_ssl_error("加载证书文件失败");
        g_ossl.SSL_CTX_free(ctx);
        return NULL;
    }
    if (g_ossl.SSL_CTX_use_PrivateKey_file(ctx, key_file, TLS_FILETYPE_PEM) != 1) {
        tls_set_ssl_error("加载私钥文件失败");
        g_ossl.SSL_CTX_free(ctx);
        return NULL;
    }
    if (g_ossl.SSL_CTX_check_private_key(ctx) != 1) {
        tls_set_ssl_error("证书与私钥不匹配");
        g_ossl.SSL_CTX_free(ctx);
        return NULL;
    }
    return ctx;
}

// 客户端公共前置：sock 校验 + SSL_new + SNI/主机名（失败返回 NULL 并清干净；成功 *out_ssl）
static void* tls_client_make_ssl(ObjSocket* sock, void* ctx, const char* host, int verify) {
    void* ssl = g_ossl.SSL_new(ctx);
    if (!ssl) {
        tls_set_ssl_error("SSL_new 失败");
        return NULL;
    }
    g_ossl.SSL_set_fd(ssl, (int)sock->fd);
    // SNI + 主机名校验：IP 字面量不发 SNI（RFC 6066 的 host_name 必须是 DNS 名）
    int is_ip = 0;
    struct in_addr ipv4;
    if (host[0] != '\0' && inet_pton(AF_INET, host, &ipv4) == 1) is_ip = 1;
    if (!is_ip && host[0] != '\0') {
        if (g_ossl.SSL_ctrl(ssl, TLS_CTRL_SET_TLSEXT_HOSTNAME, TLS_NAMETYPE_HOST_NAME,
                            (void*)host) != 1) {
            tls_set_ssl_error("设置 SNI 失败");
            g_ossl.SSL_free(ssl);
            return NULL;
        }
    }
    if (verify && !is_ip && host[0] != '\0') {
        if (g_ossl.SSL_set1_host) {
            if (g_ossl.SSL_set1_host(ssl, host) != 1) {
                tls_set_ssl_error("设置主机名校验失败");
                g_ossl.SSL_free(ssl);
                return NULL;
            }
        }
        // 老 OpenSSL（<1.1）没有 SSL_set1_host 时只能校链、不校主机名；不往 lastError 写提示，
        //   否则握手成功时 tls.lastError() 也会带着一句话，看起来像出过错。
    }
    return ssl;
}

static Value tls_client_func(int argc, Value* args) {
    ObjSocket* sock = NULL;
    if (argc < 2 || !tls_arg_is_socket(args[0], &sock)) {
        native_throw_error("tls.client(socket, host, verify = true, caFile = \"\", timeoutMs = 10000)："
                           "第 1 个参数必须是 Socket");
        return val_null();
    }
    const char* host = argc >= 2 ? tls_arg_string(args[1]) : NULL;
    if (!host) {
        native_throw_error("tls.client：第 2 个参数 host 必须是 string");
        return val_null();
    }
    if (sock->fd == INVALID_SOCKET_FD || sock->type != SOCKET_TYPE_TCP) {
        tls_set_error("tls.client：socket 已关闭或不是 TCP");
        return val_null();
    }
    if (sock->is_listening) {
        tls_set_error("tls.client：这是监听 socket（应先 accept 拿到连接）");
        return val_null();
    }
    if (sock->tls_ssl) {
        native_throw_error("tls.client：该 socket 已经包过 TLS");
        return val_null();
    }
    int verify = argc >= 3 ? tls_arg_bool(args[2], 1) : 1;
    const char* ca_file = argc >= 4 ? tls_arg_string(args[3]) : NULL;
    if (ca_file && ca_file[0] == '\0') ca_file = NULL;
    int timeout_ms = argc >= 5 ? tls_arg_int(args[4], 10000) : 10000;
    g_last_error[0] = '\0';

    if (!tls_ensure_loaded()) {
        native_throw_error(g_ossl.init_err[0] ? g_ossl.init_err : "TLS 不可用：OpenSSL 未加载");
        return val_null();
    }

    void* ctx = tls_client_make_ctx(verify, ca_file);
    if (!ctx) return val_null();

    void* ssl = tls_client_make_ssl(sock, ctx, host, verify);
    if (!ssl) {
        g_ossl.SSL_CTX_free(ctx);
        return val_null();
    }

    sock->tls_ssl = ssl;
    sock->tls_ctx = ctx;
    if (!tls_do_handshake(sock, 0, timeout_ms)) {
        tls_socket_free_handles(ssl, ctx);
        sock->tls_ssl = NULL;
        sock->tls_ctx = NULL;
        return val_null();
    }
    sock->last_error = 0;
    if (g_ossl.ERR_clear_error) g_ossl.ERR_clear_error();
    return val_obj((Object*)sock);
}

static Value tls_server_func(int argc, Value* args) {
    ObjSocket* sock = NULL;
    if (argc < 3 || !tls_arg_is_socket(args[0], &sock)) {
        native_throw_error("tls.server(socket, certPem, keyPem, timeoutMs = 10000)："
                           "第 1 个参数必须是 Socket");
        return val_null();
    }
    const char* cert_pem = tls_arg_string(args[1]);
    const char* key_pem = tls_arg_string(args[2]);
    if (!cert_pem || !key_pem) {
        native_throw_error("tls.server：certPem / keyPem 必须是 string");
        return val_null();
    }
    int timeout_ms = argc >= 4 ? tls_arg_int(args[3], 10000) : 10000;
    if (sock->fd == INVALID_SOCKET_FD || sock->type != SOCKET_TYPE_TCP || sock->is_listening) {
        tls_set_error("tls.server：需要一个已 accept 的 TCP 连接");
        return val_null();
    }
    if (sock->tls_ssl) {
        native_throw_error("tls.server：该 socket 已经包过 TLS");
        return val_null();
    }
    g_last_error[0] = '\0';
    if (!tls_ensure_loaded()) {
        native_throw_error(g_ossl.init_err[0] ? g_ossl.init_err : "TLS 不可用：OpenSSL 未加载");
        return val_null();
    }
    void* ctx = tls_server_ctx_from_pem(cert_pem, key_pem);
    if (!ctx) return val_null();
    return tls_attach_and_handshake(sock, ctx, 1, timeout_ms);
}

static Value tls_server_file_func(int argc, Value* args) {
    ObjSocket* sock = NULL;
    if (argc < 3 || !tls_arg_is_socket(args[0], &sock)) {
        native_throw_error("tls.serverFile(socket, certFile, keyFile, timeoutMs = 10000)："
                           "第 1 个参数必须是 Socket");
        return val_null();
    }
    const char* cert_file = tls_arg_string(args[1]);
    const char* key_file = tls_arg_string(args[2]);
    if (!cert_file || !key_file) {
        native_throw_error("tls.serverFile：certFile / keyFile 必须是 string");
        return val_null();
    }
    int timeout_ms = argc >= 4 ? tls_arg_int(args[3], 10000) : 10000;
    if (sock->fd == INVALID_SOCKET_FD || sock->type != SOCKET_TYPE_TCP || sock->is_listening) {
        tls_set_error("tls.serverFile：需要一个已 accept 的 TCP 连接");
        return val_null();
    }
    if (sock->tls_ssl) {
        native_throw_error("tls.serverFile：该 socket 已经包过 TLS");
        return val_null();
    }
    g_last_error[0] = '\0';
    if (!tls_ensure_loaded()) {
        native_throw_error(g_ossl.init_err[0] ? g_ossl.init_err : "TLS 不可用：OpenSSL 未加载");
        return val_null();
    }
    void* ctx = tls_server_ctx_from_files(cert_file, key_file);
    if (!ctx) return val_null();
    return tls_attach_and_handshake(sock, ctx, 1, timeout_ms);
}

static Value tls_peek_sni_func(int argc, Value* args) {
    ObjSocket* sock = NULL;
    if (argc < 1 || !tls_arg_is_socket(args[0], &sock)) {
        native_throw_error("tls.peekSni(socket, timeoutMs = 5000)：第 1 个参数必须是 Socket");
        return val_null();
    }
    int timeout_ms = argc >= 2 ? tls_arg_int(args[1], 5000) : 5000;
    g_last_error[0] = '\0';

    // 已经握手过的 socket：直接问 OpenSSL 记录下来的 SNI（若运行时支持）
    if (sock->tls_ssl) {
        if (g_ossl.loaded && g_ossl.SSL_get_servername) {
            const char* name = g_ossl.SSL_get_servername(sock->tls_ssl, 0);
            if (!name) name = "";
            return val_obj((Object*)str_copy(name, (int)strlen(name)));
        }
        return val_obj((Object*)str_copy("", 0));
    }
    if (sock->fd == INVALID_SOCKET_FD) return val_null();
    if (sock->type != SOCKET_TYPE_TCP || sock->is_listening) {
        tls_set_error("tls.peekSni：需要已连接的 TCP socket");
        return val_null();
    }

    unsigned char* wire = (unsigned char*)malloc(TLS_PEEK_WIRE_CAP);
    unsigned char* payload = (unsigned char*)malloc(TLS_PEEK_PAYLOAD_CAP + 1);
    if (!wire || !payload) {
        free(wire);
        free(payload);
        return val_null();
    }
    char sni[256];
    sni[0] = '\0';
    int outcome = 0;    // 0 = 超时/错误（null）; 1 = 非 TLS / 无 SNI（""）; 2 = 拿到 SNI
    int64_t deadline = timeout_ms > 0 ? tls_now_ms() + timeout_ms : -1;
    int last_n = -1;

    for (;;) {
        int w = tls_fd_wait(sock->fd, 0, deadline);
        if (w == 0) {
            sock->last_error = TLS_TIMEOUT_ERR;
            tls_set_error("tls.peekSni 等待 ClientHello 超时（%d ms）", timeout_ms);
            outcome = 0;
            break;
        }
        if (w < 0) {
            sock->last_error = 1;
            tls_set_error("tls.peekSni 等待失败（select 错误 %d）", tls_os_error());
            outcome = 0;
            break;
        }
        int n = recv(TLS_FD(sock->fd), (char*)wire, TLS_PEEK_WIRE_CAP, MSG_PEEK);
        if (n < 0) {
            int err = tls_os_error();
            if (err == TLS_WOULDBLOCK_ERR) {
                tls_sleep_ms(2);
                continue;
            }
#ifdef _WIN32
            if (err == WSAEINTR) continue;
#else
            if (err == EINTR) continue;
#endif
            sock->last_error = err;
            tls_set_error("tls.peekSni：recv(MSG_PEEK) 失败（%d）", err);
            outcome = 0;
            break;
        }
        if (n == 0) {
            tls_set_error("tls.peekSni：对端已关闭连接");
            outcome = 0;
            break;
        }
        int plen = 0;
        int st = tls_parse_client_hello_peek(wire, n, payload, &plen, sni, sizeof(sni));
        if (st == 2) {
            outcome = 2;
            break;
        }
        if (st == 1) {
            outcome = 1;
            break;
        }
        // 需要更多字节：若 socket 已就绪但字节数没变化，小睡一下避免忙等
        if (n == last_n) {
            tls_sleep_ms(2);
            if (deadline >= 0 && tls_now_ms() >= deadline) {
                sock->last_error = TLS_TIMEOUT_ERR;
                tls_set_error("tls.peekSni 等待 ClientHello 完整超时（%d ms）", timeout_ms);
                outcome = 0;
                break;
            }
        }
        last_n = n;
    }

    free(wire);
    free(payload);

    if (outcome == 2) {
        return val_obj((Object*)str_copy(sni, (int)strlen(sni)));
    }
    if (outcome == 1) {
        return val_obj((Object*)str_copy("", 0));
    }
    return val_null();
}

static Value tls_available_func(int argc, Value* args) {
    (void)argc; (void)args;
    return val_bool(tls_ensure_loaded() ? true : false);
}

static Value tls_version_func(int argc, Value* args) {
    (void)argc; (void)args;
    if (!tls_ensure_loaded() || !g_ossl.OpenSSL_version) {
        return val_obj((Object*)str_copy("", 0));
    }
    const char* v = g_ossl.OpenSSL_version(0);   // OPENSSL_VERSION = 0
    if (!v) v = "";
    return val_obj((Object*)str_copy(v, (int)strlen(v)));
}

static Value tls_negotiated_func(int argc, Value* args) {
    ObjSocket* sock = NULL;
    if (argc < 1 || !tls_arg_is_socket(args[0], &sock)) {
        native_throw_error("tls.negotiated(socket)：参数必须是 Socket");
        return val_null();
    }
    if (!sock->tls_ssl || !g_ossl.loaded || !g_ossl.SSL_get_version) {
        return val_obj((Object*)str_copy("", 0));
    }
    const char* v = g_ossl.SSL_get_version(sock->tls_ssl);
    if (!v) v = "";
    return val_obj((Object*)str_copy(v, (int)strlen(v)));
}

static Value tls_cipher_func(int argc, Value* args) {
    ObjSocket* sock = NULL;
    if (argc < 1 || !tls_arg_is_socket(args[0], &sock)) {
        native_throw_error("tls.cipher(socket)：参数必须是 Socket");
        return val_null();
    }
    if (!sock->tls_ssl || !g_ossl.loaded || !g_ossl.SSL_get_current_cipher || !g_ossl.SSL_CIPHER_get_name) {
        return val_obj((Object*)str_copy("", 0));
    }
    void* c = g_ossl.SSL_get_current_cipher(sock->tls_ssl);
    const char* name = c ? g_ossl.SSL_CIPHER_get_name(c) : NULL;
    if (!name) name = "";
    return val_obj((Object*)str_copy(name, (int)strlen(name)));
}

static Value tls_verify_result_func(int argc, Value* args) {
    ObjSocket* sock = NULL;
    if (argc < 1 || !tls_arg_is_socket(args[0], &sock)) {
        native_throw_error("tls.verifyResult(socket)：参数必须是 Socket");
        return val_int(-1);
    }
    if (!sock->tls_ssl || !g_ossl.loaded) return val_int(-1);
    return val_int((int64_t)g_ossl.SSL_get_verify_result(sock->tls_ssl));
}

static Value tls_is_tls_func(int argc, Value* args) {
    ObjSocket* sock = NULL;
    if (argc < 1 || !tls_arg_is_socket(args[0], &sock)) return val_bool(false);
    return val_bool(sock->tls_ssl != NULL);
}

static Value tls_server_name_func(int argc, Value* args) {
    ObjSocket* sock = NULL;
    if (argc < 1 || !tls_arg_is_socket(args[0], &sock)) {
        native_throw_error("tls.serverName(socket)：参数必须是 Socket");
        return val_null();
    }
    if (!sock->tls_ssl || !g_ossl.loaded || !g_ossl.SSL_get_servername) {
        return val_obj((Object*)str_copy("", 0));
    }
    const char* name = g_ossl.SSL_get_servername(sock->tls_ssl, 0);
    if (!name) name = "";
    return val_obj((Object*)str_copy(name, (int)strlen(name)));
}

// 已解密但尚未被 recv 取走的字节数（OpenSSL 内部缓冲）。
//   select() 只看内核 fd 是否有新字节 ⇒ SSL 缓冲里的数据不会让 select 醒；
//   用 select 驱动 TLS 的循环要先看这里 > 0。
static Value tls_pending_func(int argc, Value* args) {
    ObjSocket* sock = NULL;
    if (argc < 1 || !tls_arg_is_socket(args[0], &sock)) {
        native_throw_error("tls.pending(socket)：参数必须是 Socket");
        return val_int(0);
    }
    if (!sock->tls_ssl || !g_ossl.loaded || !g_ossl.SSL_pending) return val_int(0);
    return val_int((int64_t)g_ossl.SSL_pending(sock->tls_ssl));
}

// ============================================================================
// 异步（asyncs）支持 —— aclient / aserver / 事件循环驱动（2027-01-01）
// ----------------------------------------------------------------------------

// 事件循环驱动握手：1 完成 / 0 还要等 / -1 失败（错误已写 lastError，句柄由调用方释放）
int tls_poll_handshake(ObjSocket* sock, int is_server) {
    void* ssl = sock ? sock->tls_ssl : NULL;
    if (!ssl || !g_ossl.loaded) return -1;
    int r = is_server ? g_ossl.SSL_accept(ssl) : g_ossl.SSL_connect(ssl);
    if (r == 1) {
        sock->last_error = 0;
        if (g_ossl.ERR_clear_error) g_ossl.ERR_clear_error();
        return 1;
    }
    int e = g_ossl.SSL_get_error(ssl, r);
    if (e == TLS_SSL_ERROR_WANT_READ || e == TLS_SSL_ERROR_WANT_WRITE) return 0;
    tls_handshake_fail_msg(ssl);
    if (sock->last_error == 0) sock->last_error = 1;
    return -1;
}

// 事件循环驱动异步 recv：1 拿到数据 / 0 还要等 / -1 对端关闭或错误（future 给 null）
int tls_poll_recv(ObjSocket* sock, char* buf, int max, int* out_n) {
    void* ssl = sock ? sock->tls_ssl : NULL;
    if (!ssl || !g_ossl.loaded) return -1;
    int n = g_ossl.SSL_read(ssl, buf, max);
    if (n > 0) {
        *out_n = n;
        return 1;
    }
    int e = g_ossl.SSL_get_error(ssl, n);
    if (e == TLS_SSL_ERROR_WANT_READ || e == TLS_SSL_ERROR_WANT_WRITE) return 0;
    if (e == TLS_SSL_ERROR_ZERO_RETURN) {
        tls_set_error("对端关闭了连接（close_notify）");
        return -1;
    }
    if (e == TLS_SSL_ERROR_SYSCALL && n == 0) {
        tls_set_error("对端关闭了连接");
        return -1;
    }
    sock->last_error = tls_os_error();
    tls_set_ssl_error("TLS 读取错误");
    return -1;
}

// select 感知：解密缓冲里还有字节 ⇒ 可读（不用等内核 fd）
int tls_has_pending(ObjSocket* sock) {
    if (!sock || !sock->tls_ssl || !g_ossl.loaded || !g_ossl.SSL_pending) return 0;
    return g_ossl.SSL_pending(sock->tls_ssl) > 0 ? 1 : 0;
}

// tls.aclient(sock, host[, verify, caFile]) -> Future（await 得 Socket|null）
//   只能在 async 函数里调用；TCP 连接本身请先 await sockets.aconnect。
static Value tls_aclient_func(int argc, Value* args) {
    ObjSocket* sock = NULL;
    if (argc < 2 || !tls_arg_is_socket(args[0], &sock)) {
        native_throw_error("tls.aclient(socket, host, verify = true, caFile = \"\")："
                           "第 1 个参数必须是 Socket");
        return val_null();
    }
    const char* host = tls_arg_string(args[1]);
    if (!host) {
        native_throw_error("tls.aclient：第 2 个参数 host 必须是 string");
        return val_null();
    }
    int verify = argc >= 3 ? tls_arg_bool(args[2], 1) : 1;
    const char* ca_file = argc >= 4 ? tls_arg_string(args[3]) : NULL;
    if (ca_file && ca_file[0] == '\0') ca_file = NULL;
    if (sock->fd == INVALID_SOCKET_FD || sock->type != SOCKET_TYPE_TCP || sock->is_listening) {
        tls_set_error("tls.aclient：需要已连接的 TCP socket（先 await sockets.aconnect）");
        return val_null();
    }
    if (sock->tls_ssl) {
        native_throw_error("tls.aclient：该 socket 已经包过 TLS");
        return val_null();
    }
    g_last_error[0] = '\0';
    if (!tls_ensure_loaded()) {
        native_throw_error(g_ossl.init_err[0] ? g_ossl.init_err : "TLS 不可用：OpenSSL 未加载");
        return val_null();
    }
    void* ctx = tls_client_make_ctx(verify, ca_file);
    if (!ctx) return val_null();
    void* ssl = tls_client_make_ssl(sock, ctx, host, verify);
    if (!ssl) {
        g_ossl.SSL_CTX_free(ctx);
        return val_null();
    }
    sock->tls_ssl = ssl;
    sock->tls_ctx = ctx;
    ObjFuture* fut = sockets_async_add_tls(sock, 0);
    if (!fut) {
        // 不在 async 里 / 注册失败：错误已挂起，清干净
        tls_socket_free_handles(ssl, ctx);
        sock->tls_ssl = NULL;
        sock->tls_ctx = NULL;
        return val_null();
    }
    return val_obj((Object*)fut);
}

// tls.aserver(sock, certPem, keyPem) -> Future（await 得 Socket|null）
static Value tls_aserver_func(int argc, Value* args) {
    ObjSocket* sock = NULL;
    if (argc < 3 || !tls_arg_is_socket(args[0], &sock)) {
        native_throw_error("tls.aserver(socket, certPem, keyPem)：第 1 个参数必须是 Socket");
        return val_null();
    }
    const char* cert_pem = tls_arg_string(args[1]);
    const char* key_pem = tls_arg_string(args[2]);
    if (!cert_pem || !key_pem) {
        native_throw_error("tls.aserver：certPem / keyPem 必须是 string");
        return val_null();
    }
    if (sock->fd == INVALID_SOCKET_FD || sock->type != SOCKET_TYPE_TCP || sock->is_listening) {
        tls_set_error("tls.aserver：需要一个已 accept 的 TCP 连接");
        return val_null();
    }
    if (sock->tls_ssl) {
        native_throw_error("tls.aserver：该 socket 已经包过 TLS");
        return val_null();
    }
    g_last_error[0] = '\0';
    if (!tls_ensure_loaded()) {
        native_throw_error(g_ossl.init_err[0] ? g_ossl.init_err : "TLS 不可用：OpenSSL 未加载");
        return val_null();
    }
    void* ctx = tls_server_ctx_from_pem(cert_pem, key_pem);
    if (!ctx) return val_null();
    void* ssl = g_ossl.SSL_new(ctx);
    if (!ssl) {
        tls_set_ssl_error("SSL_new 失败");
        g_ossl.SSL_CTX_free(ctx);
        return val_null();
    }
    if (g_ossl.ERR_clear_error) g_ossl.ERR_clear_error();
    g_ossl.SSL_set_fd(ssl, (int)sock->fd);
    sock->tls_ssl = ssl;
    sock->tls_ctx = ctx;
    ObjFuture* fut = sockets_async_add_tls(sock, 1);
    if (!fut) {
        tls_socket_free_handles(ssl, ctx);
        sock->tls_ssl = NULL;
        sock->tls_ctx = NULL;
        return val_null();
    }
    return val_obj((Object*)fut);
}

static Value tls_last_error_func(int argc, Value* args) {
    (void)argc; (void)args;
    return val_obj((Object*)str_copy(g_last_error, (int)strlen(g_last_error)));
}

// ============================================================================
// 模块初始化 / 方法注册
// ============================================================================

void tls_init_module(void) {
    // 不在注册/导入时加载 OpenSSL：
    //   · 编译器做 `--check` 也会调用本函数注册元信息，那里不该去碰 DLL；
    //   · 运行期第一次真正用到（available()/client/server/…）再懒加载，失败也只在用时报错。

    // 客户端：tls.client(sock, host[, verify, caFile, timeoutMs]) -> Socket|null
    TypeKind client_params[] = {TYPE_SOCKET, TYPE_STRING, TYPE_BOOL, TYPE_STRING};
    native_register_module_method("tls", "client", tls_client_func, &NATIVE_T_SOCKET,
                                  NATIVE_VARARG(2, 5, 4, client_params, TYPE_INT));

    // 服务端（内存 PEM）：tls.server(sock, certPem, keyPem[, timeoutMs]) -> Socket|null
    TypeKind server_params[] = {TYPE_SOCKET, TYPE_STRING, TYPE_STRING};
    native_register_module_method("tls", "server", tls_server_func, &NATIVE_T_SOCKET,
                                  NATIVE_VARARG(3, 4, 3, server_params, TYPE_INT));

    // 异步握手：tls.aclient(sock, host[, verify, caFile]) / tls.aserver(sock, certPem, keyPem)
    //   只能在 async 函数里调用，await 得 Socket|null（配合 sockets.aconnect / aaccept）
    TypeKind aclient_params[] = {TYPE_SOCKET, TYPE_STRING, TYPE_BOOL};
    native_register_module_method("tls", "aclient", tls_aclient_func, &NATIVE_T_FUTURE,
                                  NATIVE_VARARG(2, 4, 3, aclient_params, TYPE_STRING));
    TypeKind aserver_params[] = {TYPE_SOCKET, TYPE_STRING, TYPE_STRING};
    native_register_module_method("tls", "aserver", tls_aserver_func, &NATIVE_T_FUTURE,
                                  NATIVE_FIXED(aserver_params));

    // 服务端（文件，支持证书链）：tls.serverFile(sock, certFile, keyFile[, timeoutMs]) -> Socket|null
    TypeKind serverfile_params[] = {TYPE_SOCKET, TYPE_STRING, TYPE_STRING};
    native_register_module_method("tls", "serverFile", tls_server_file_func, &NATIVE_T_SOCKET,
                                  NATIVE_VARARG(3, 4, 3, serverfile_params, TYPE_INT));

    // 窥探 ClientHello SNI：tls.peekSni(sock[, timeoutMs]) -> string|null
    TypeKind peek_params[] = {TYPE_SOCKET};
    native_register_module_method("tls", "peekSni", tls_peek_sni_func, &NATIVE_T_STRING,
                                  NATIVE_VARARG(1, 2, 1, peek_params, TYPE_INT));

    native_register_module_method("tls", "available", tls_available_func, &NATIVE_T_BOOL,
                                  NATIVE_FIXED_NONE(0));
    native_register_module_method("tls", "version", tls_version_func, &NATIVE_T_STRING,
                                  NATIVE_FIXED_NONE(0));

    TypeKind sock1_params[] = {TYPE_SOCKET};
    native_register_module_method("tls", "negotiated", tls_negotiated_func, &NATIVE_T_STRING,
                                  NATIVE_FIXED(sock1_params));
    native_register_module_method("tls", "cipher", tls_cipher_func, &NATIVE_T_STRING,
                                  NATIVE_FIXED(sock1_params));
    native_register_module_method("tls", "verifyResult", tls_verify_result_func, &NATIVE_T_INT,
                                  NATIVE_FIXED(sock1_params));
    native_register_module_method("tls", "isTls", tls_is_tls_func, &NATIVE_T_BOOL,
                                  NATIVE_FIXED(sock1_params));
    native_register_module_method("tls", "serverName", tls_server_name_func, &NATIVE_T_STRING,
                                  NATIVE_FIXED(sock1_params));
    native_register_module_method("tls", "pending", tls_pending_func, &NATIVE_T_INT,
                                  NATIVE_FIXED(sock1_params));
    native_register_module_method("tls", "lastError", tls_last_error_func, &NATIVE_T_STRING,
                                  NATIVE_FIXED_NONE(0));
}
