// ============================================================================
// Leno Sockets 模块 - Socket 实例方法风格
//
// 使用方式:
//   import sockets
//   Socket server = sockets.listen(host, port)
//   Socket client = sockets.connect(host, port)
//   server.accept()  server.send()  server.recv()  server.close()
//   client.send()    client.recv()  client.close()
//
// UDP:
//   Socket sock = sockets.udp_bind(host, port)
//   sock.sendto(data, addr, port)
//   sock.recvfrom(max_bytes)
//   sock.set_nonblocking(true)
// ============================================================================

// 必须在任何其他头文件之前包含 winsock2.h，否则会导致 windows.h 被先包含的警告
#ifdef _WIN32
    // ★ 必须在 winsock2.h 之前定义（TH14，2026-10-20）
    //   Windows 的 `fd_set` 是**固定 64 项**的数组（FD_SETSIZE=64），`FD_SET` 只写不检查上限
    //   ⇒ 挂起的 async IO / select 入参超过 64 个时**越界写栈**，表现为"跑到 65 个连接就卡死/崩溃"。
    //   实测：N=2 正常、N=70 必卡。这里放宽到 1024（每份 fd_set ≈ 8KB 栈，可接受）。
    #ifndef FD_SETSIZE
        #define FD_SETSIZE 1024
    #endif
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <windows.h>
#endif

#include "include/native.h"
#include "include/leno_value.h"
#include "include/leno_tls.h"
#include <string.h>
#include <stdlib.h>

// ============================================================================
// 跨平台支持
// ============================================================================

#ifdef _WIN32
    #ifdef _MSC_VER
        #pragma comment(lib, "ws2_32.lib")
    #endif
    #define SOCKET_ERROR_VAL SOCKET_ERROR
    #define CLOSE_SOCKET(s) closesocket(s)
    #define GET_ERROR() WSAGetLastError()
#else
    #include <sys/socket.h>
    #include <netinet/in.h>
    #include <arpa/inet.h>
    #include <unistd.h>
    #include <fcntl.h>
    #include <errno.h>
    #include <netdb.h>
    #define SOCKET_ERROR_VAL (-1)
    #define CLOSE_SOCKET(s) close(s)
    #define GET_ERROR() errno
#endif

// ============================================================================
// 前向声明（定义在 object/object_socket.c 中）
// ============================================================================

extern void socket_register_method(const char* name, ObjNative* method,
                                  TypeKind return_type, TypeKind return_element_type,
                                  NativeParamSpec params);
extern void socket_init_methods(void);
extern ObjNative* make_native(NativeFn fn, int arity, const char* name);

// ============================================================================
// Async I/O 内部实现 - 利用 select 多路复用
// ============================================================================

// 前向声明（定义在本文件后续位置）
static ObjSocket* create_socket_obj(socket_fd_t fd, int type);
static inline int socket_is_valid(ObjSocket* sock);

// 异步 I/O 表：**动态扩容**（TH14，2026-10-20）
//   原先固定 64 项（`AsyncIORequest g_async_requests[64]`），第 65 个并发挂起直接
//   报「注册异步 I/O 失败（可能已达上限）」—— 64 个连接就到顶，根本不是"海量连接"。
//   现在按需翻倍；初始容量保持 64（绝大多数小脚本不会因此多占内存）。
#define ASYNC_IO_INITIAL_CAPACITY 64

// 异步操作类型
typedef enum { ASYNC_OP_RECV = 1, ASYNC_OP_ACCEPT, ASYNC_OP_CONNECT, ASYNC_OP_TLS } AsyncOpType;

// 异步 I/O 请求
typedef struct {
    ObjSocket*    sock;        // 关联的 socket
    ObjFuture*    future;      // 等待者 Future
    AsyncOpType   op;          // 操作类型
    char*         buffer;      // recv 缓冲区
    int           buf_size;    // 缓冲区大小
    int           active;      // 是否仍在等待
    int           tls_server;  // ★ 2027-01-01：op == ASYNC_OP_TLS 时 1 = SSL_accept / 0 = SSL_connect
} AsyncIORequest;

static AsyncIORequest* g_async_requests = NULL;
static int g_async_count = 0;        // 已用槽位数（含 inactive；poll 里会压缩掉）
static int g_async_capacity = 0;
// 每轮 poll 从哪里开始把 socket 塞进 fd_set（TH16）
//   为什么需要：fd_set 最多装 FD_SETSIZE 个，若每轮都从下标 0 开始，
//   前 1024 个长期不可读的请求会把名额占满 ⇒ **后面的请求永远轮不到** ✗
static int g_async_scan_start = 0;

// 注册异步操作，返回 0 成功
static int async_add(ObjSocket* sock, ObjFuture* future, AsyncOpType op, char* buf, int buf_size,
                     int tls_server) {
    if (g_async_count >= g_async_capacity) {
        int new_cap = (g_async_capacity == 0) ? ASYNC_IO_INITIAL_CAPACITY : g_async_capacity * 2;
        AsyncIORequest* grown = (AsyncIORequest*)realloc(g_async_requests,
                                                         sizeof(AsyncIORequest) * (size_t)new_cap);
        if (!grown) return -1;
        g_async_requests = grown;
        g_async_capacity = new_cap;
    }
    AsyncIORequest* r = &g_async_requests[g_async_count++];
    r->sock = sock;
    r->future = future;
    r->op = op;
    r->buffer = buf;
    r->buf_size = buf_size;
    r->active = 1;
    r->tls_server = tls_server;
    return 0;
}

// 把 inactive 的槽位压掉（并释放它们的 buffer）
//   为什么必须单独有个函数：取消（超时 / 协程结束）只把 active 置 0，槽位还占着；
//   若"全部 inactive"时 poll 直接 return，就永远等不到压缩 ⇒ 泄漏 + `has_async_io` 恒 > 0
//   ⇒ `asyncs.run()` 永不返回 ✗
static void async_compact(void) {
    int w = 0;
    for (int i = 0; i < g_async_count; i++) {
        if (g_async_requests[i].active) {
            if (w != i) g_async_requests[w] = g_async_requests[i];
            w++;
        } else if (g_async_requests[i].buffer) {
            free(g_async_requests[i].buffer);
            g_async_requests[i].buffer = NULL;
        }
    }
    g_async_count = w;
    // 重排后游标要收进新长度内（否则取模会跳过一批）
    if (g_async_count > 0) {
        g_async_scan_start %= g_async_count;
    } else {
        g_async_scan_start = 0;
    }
}

// 供 event_loop_run 调用: 用 select 等待就绪的 socket，执行真正的 I/O，完成 Future
int sockets_poll_async_io(uint64_t timeout_ms) {
    if (g_async_count == 0) return 0;
    async_compact();
    if (g_async_count == 0) return 0;          // 全是已取消的请求 ⇒ 没事可等

    fd_set readfds, writefds, exceptfds;
    FD_ZERO(&readfds);
    FD_ZERO(&writefds);
    FD_ZERO(&exceptfds);
    socket_fd_t max_fd = 0;
    int has_pending = 0;

    int nset = 0;
    int total = g_async_count;
    // 从游标处环形扫描：保证"超过 FD_SETSIZE 的部分"下一轮也能轮到（TH16）
    for (int k = 0; k < total && nset < FD_SETSIZE; k++) {
        int i = (g_async_scan_start + k) % total;
        AsyncIORequest* r = &g_async_requests[i];
        if (!r->active || !socket_is_valid(r->sock)) continue;
        // connect 的"就绪"通常是**可写**（握手完成），但**连接被拒绝时 Windows 只报可读**
        //   ⇒ 两个集合都登记，处理时取"任一"（TH17 实测：只登记可写会让 connect 失败
        //     的那次永远不被处理 ⇒ 协程永久挂起 ⇒ run() 卡死）
        //   TLS 握手同理：进行到哪一步未知 ⇒ 可读/可写都登记
        if (r->op == ASYNC_OP_CONNECT || r->op == ASYNC_OP_TLS) {
            FD_SET(r->sock->fd, &writefds);
            FD_SET(r->sock->fd, &readfds);
            FD_SET(r->sock->fd, &exceptfds);
        } else {
            FD_SET(r->sock->fd, &readfds);
        }
        if (r->sock->fd > max_fd) max_fd = r->sock->fd;
        nset++;
        has_pending = 1;
    }
    if (total > 0) {
        g_async_scan_start = (g_async_scan_start + nset) % total;   // 下一轮从没查过的开始
    }
    if (!has_pending) return 0;

    struct timeval tv;
    tv.tv_sec  = (long)(timeout_ms / 1000);
    tv.tv_usec = (long)((timeout_ms % 1000) * 1000);

    int ret = select((int)(max_fd + 1), &readfds, &writefds, &exceptfds, &tv);
    if (ret <= 0) return 0;

    int done = 0;
    for (int i = 0; i < g_async_count; i++) {
        AsyncIORequest* r = &g_async_requests[i];
        if (!r->active) continue;
        int ready = (r->op == ASYNC_OP_CONNECT || r->op == ASYNC_OP_TLS)
                      ? (FD_ISSET(r->sock->fd, &writefds)
                         || FD_ISSET(r->sock->fd, &readfds)
                         || FD_ISSET(r->sock->fd, &exceptfds))
                      : FD_ISSET(r->sock->fd, &readfds);
        if (!ready) continue;

        if (r->op == ASYNC_OP_TLS) {
            // ★ 2027-01-01：TLS 握手（tls.aclient / tls.aserver）
            int hres = tls_poll_handshake(r->sock, r->tls_server);
            if (hres == 0) continue;   // WANT_READ/WANT_WRITE：下轮继续等
            r->active = 0;
            if (hres == 1) {
                future_complete(r->future, val_obj((Object*)r->sock));
            } else {
                // 失败：释放 SSL/SSL_CTX，future 给 null
                if (r->sock->tls_ssl || r->sock->tls_ctx) {
                    tls_socket_free_handles(r->sock->tls_ssl, r->sock->tls_ctx);
                    r->sock->tls_ssl = NULL;
                    r->sock->tls_ctx = NULL;
                }
                future_complete(r->future, val_null());
            }
            done++;
        } else if (r->op == ASYNC_OP_CONNECT) {
            // 三次握手完成（或失败）：用 SO_ERROR 判定结果（TH17）
            int so_err = 0;
            socklen_t elen = sizeof(so_err);
            getsockopt(r->sock->fd, SOL_SOCKET, SO_ERROR, (char*)&so_err, &elen);

            r->active = 0;
            if (so_err == 0) {
                r->sock->is_connected = 1;
                future_complete(r->future, val_obj((Object*)r->sock));
            } else {
                r->sock->last_error = so_err;
                CLOSE_SOCKET(r->sock->fd);
                r->sock->fd = INVALID_SOCKET_FD;
                future_complete(r->future, val_null());
            }
            done++;
        } else if (r->op == ASYNC_OP_RECV) {
            if (r->sock->tls_ssl) {
                // ★ 2027-01-01：已包 TLS 的 arecv —— SSL_read 非阻塞推进
                int tn = 0;
                int tres = tls_poll_recv(r->sock, r->buffer, r->buf_size, &tn);
                if (tres == 0) continue;   // WANT_READ/WANT_WRITE：下轮继续等
                r->active = 0;
                if (tres == 1) {
                    ObjString* s = str_new(r->buffer, tn);
                    future_complete(r->future, val_obj((Object*)s));
                } else {
                    future_complete(r->future, val_null());
                }
                done++;
            } else {
                int n = recv(r->sock->fd, r->buffer, r->buf_size, 0);
                r->active = 0;
                if (n > 0) {
                    ObjString* s = str_new(r->buffer, n);
                    future_complete(r->future, val_obj((Object*)s));
                } else {
                    // 出错或关闭
                    future_complete(r->future, val_null());
                }
                done++;
            }
        } else if (r->op == ASYNC_OP_ACCEPT) {
            struct sockaddr_in addr;
            socklen_t len = sizeof(addr);
            socket_fd_t cfd = accept(r->sock->fd, (struct sockaddr*)&addr, &len);
            r->active = 0;
            if (cfd != INVALID_SOCKET_FD) {
                ObjSocket* cs = create_socket_obj(cfd, SOCKET_TYPE_TCP);
                if (cs) {
                    cs->is_connected = 1;
                    future_complete(r->future, val_obj((Object*)cs));
                } else {
                    CLOSE_SOCKET(cfd);
                    future_complete(r->future, val_null());
                }
            } else {
                future_complete(r->future, val_null());
            }
            done++;
        }
    }

    async_compact();          // 移除本轮完成/取消的项
    return done;
}

// 查询是否有待处理的异步 I/O 请求
//   ★ 只数 **active**（TH15）：以前返回 g_async_count（含已取消但还没压缩的槽位）
//   ⇒ 超时取消后 run() 仍以为"有活要干"，永远不返回 ✗
int sockets_has_async_io(void) {
    int n = 0;
    for (int i = 0; i < g_async_count; i++) {
        if (g_async_requests[i].active) n++;
    }
    return n;
}

// 清理某个协程关联的所有异步请求（协程结束 / **超时**时调用，TH15）
//   ★ 顺手释放 buffer：否则取消掉的 recv 会带着自己的 malloc 缓冲区一直留着
//     （以前只在 poll 的压缩里 free，而"全部 inactive"时 poll 根本走不到那里）
void sockets_cancel_async(ObjCoroutine* co) {
    for (int i = 0; i < g_async_count; i++) {
        AsyncIORequest* r = &g_async_requests[i];
        if (!r->active) continue;
        if (r->future && r->future->waiter == co) {
            r->active = 0;
            // ★ 2027-01-01：被取消的是 TLS 握手 ⇒ SSL/SSL_CTX 挂在 socket 上没人管了，
            //   必须就地释放（否则 socket 被 GC 时句柄还在，泄漏 + close_notify 乱发）
            if (r->op == ASYNC_OP_TLS && (r->sock->tls_ssl || r->sock->tls_ctx)) {
                tls_socket_free_handles(r->sock->tls_ssl, r->sock->tls_ctx);
                r->sock->tls_ssl = NULL;
                r->sock->tls_ctx = NULL;
            }
            if (r->buffer) {
                free(r->buffer);
                r->buffer = NULL;
            }
        }
    }
}

// ============================================================================
// TLS 异步握手注册（tls.aclient / tls.aserver 用，2027-01-01）
// ============================================================================
ObjFuture* sockets_async_add_tls(ObjSocket* sock, int is_server) {
    ObjCoroutine* co = vm_current_coroutine();
    if (!co) {
        native_throw_error("tls.aclient/aserver 只能在 async 函数中使用");
        return NULL;
    }
    if (!socket_is_valid(sock)) {
        native_throw_error("tls.aclient/aserver：socket 已关闭");
        return NULL;
    }
    if (!sock->tls_ssl) {
        native_throw_error("sockets_async_add_tls：内部错误（SSL 未挂到 socket 上）");
        return NULL;
    }
    // 握手全程非阻塞推进（poll 里按 fd 可读/可写驱动）
    if (!sock->is_nonblocking) {
        tls_fd_set_nonblocking(sock->fd, 1);
        sock->is_nonblocking = 1;
    }
    ObjFuture* future = future_new();
    future->waiter = co;
    gc_write_barrier_obj((Object*)future, (Object*)co);
    if (async_add(sock, future, ASYNC_OP_TLS, NULL, 0, is_server) != 0) {
        native_throw_error("注册异步 I/O 失败（可能已达上限）");
        return NULL;
    }
    co->waiting_for = future;
    gc_write_barrier_obj((Object*)co, (Object*)future);
    return future;
}

// ============================================================================
// Socket 实例方法编译期元信息注册（在 native_register_all_instance_method_metas 中调用）
// ============================================================================
void sockets_init_instance_methods(void) {

    /* sock.send(data[, timeoutMs]) -> bool（2027-01-01：可选 per-call 超时） */
    TypeKind send_params[] = {TYPE_STRING, TYPE_INT};
    native_register_instance_method_meta_with_params("Socket", "send", NATIVE_ARITY_VARARG, 1, 2, TYPE_BOOL, TYPE_UNKNOWN, send_params);

    /* sock.recv(max_bytes[, timeoutMs]) -> string|null */
    TypeKind recv_params[] = {TYPE_INT, TYPE_INT};
    native_register_instance_method_meta_with_params("Socket", "recv", NATIVE_ARITY_VARARG, 1, 2, TYPE_STRING, TYPE_UNKNOWN, recv_params);

    /* sock.close() -> null */
    TypeKind no_params[] = {};
    native_register_instance_method_meta_with_params("Socket", "close", 0, -1, -1, TYPE_NULL, TYPE_UNKNOWN, no_params);

    /* sock.accept() -> Socket|null */
    native_register_instance_method_meta_with_params("Socket", "accept", 0, -1, -1, TYPE_SOCKET, TYPE_UNKNOWN, no_params);

    /* sock.sendto(data, addr, port) -> bool */
    TypeKind sendto_params[] = {TYPE_STRING, TYPE_STRING, TYPE_INT};
    native_register_instance_method_meta_with_params("Socket", "sendto", 3, -1, -1, TYPE_BOOL, TYPE_UNKNOWN, sendto_params);

    /* sock.recvfrom(max_bytes) -> [data, addr, port]|null
       ★ 2026-11-30：编译期规格也必须是 Array（实际返回 `[string, string, int]`）。
         原来错标成 string ⇒ `Array[any] r = s.recvfrom(n)` 编译失败、`string t = ...` 反而能编过。 */
    TypeKind recvfrom_params[] = {TYPE_INT};
    native_register_instance_method_meta_with_params("Socket", "recvfrom", 1, -1, -1, TYPE_ARRAY, TYPE_ANY, recvfrom_params);

    /* sock.set_nonblocking(nonblocking) -> bool */
    TypeKind set_nonblocking_params[] = {TYPE_BOOL};
    native_register_instance_method_meta_with_params("Socket", "set_nonblocking", 1, -1, -1, TYPE_BOOL, TYPE_UNKNOWN, set_nonblocking_params);

    /* sock.peer_addr() -> string|null */
    native_register_instance_method_meta_with_params("Socket", "peer_addr", 0, -1, -1, TYPE_STRING, TYPE_UNKNOWN, no_params);

    /* sock.peer_port() -> int|null */
    native_register_instance_method_meta_with_params("Socket", "peer_port", 0, -1, -1, TYPE_INT, TYPE_UNKNOWN, no_params);

    /* sock.local_addr() -> string|null */
    native_register_instance_method_meta_with_params("Socket", "local_addr", 0, -1, -1, TYPE_STRING, TYPE_UNKNOWN, no_params);

    /* sock.local_port() -> int|null */
    native_register_instance_method_meta_with_params("Socket", "local_port", 0, -1, -1, TYPE_INT, TYPE_UNKNOWN, no_params);

    /* sock.fd() / sock.detach() -> int（2026-10-20：跨线程交接） */
    native_register_instance_method_meta_with_params("Socket", "fd", 0, -1, -1, TYPE_INT, TYPE_UNKNOWN, no_params);
    native_register_instance_method_meta_with_params("Socket", "detach", 0, -1, -1, TYPE_INT, TYPE_UNKNOWN, no_params);

    /* sock.error() -> int */
    native_register_instance_method_meta_with_params("Socket", "error", 0, -1, -1, TYPE_INT, TYPE_UNKNOWN, no_params);

    /* sock.shutdown(how) -> bool */
    TypeKind shutdown_params[] = {TYPE_INT};
    native_register_instance_method_meta_with_params("Socket", "shutdown", 1, -1, -1, TYPE_BOOL, TYPE_UNKNOWN, shutdown_params);

    /* sock.set_timeout(ms) -> bool */
    TypeKind set_timeout_params[] = {TYPE_INT};
    native_register_instance_method_meta_with_params("Socket", "set_timeout", 1, -1, -1, TYPE_BOOL, TYPE_UNKNOWN, set_timeout_params);

    /* sock.arecv(max_bytes) -> Future (异步接收) */
    TypeKind arecv_params[] = {TYPE_INT};
    native_register_instance_method_meta_with_params("Socket", "arecv", 1, -1, -1, TYPE_FUTURE, TYPE_STRING, arecv_params);

    /* sock.aaccept() -> Future (异步接受连接) */
    native_register_instance_method_meta_with_params("Socket", "aaccept", 0, -1, -1, TYPE_FUTURE, TYPE_SOCKET, no_params);
}

// ============================================================================
// 模块初始化状态
// ============================================================================

static int sockets_initialized = 0;

// 初始化 Winsock（Windows 需要）
static int init_sockets(void) {
    if (sockets_initialized) return 1;

#ifdef _WIN32
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0) {
        return 0;
    }
#endif

    sockets_initialized = 1;
    return 1;
}

// 创建新的 Socket 对象
static ObjSocket* create_socket_obj(socket_fd_t fd, int type) {
    ObjSocket* sock = (ObjSocket*)gc_alloc(sizeof(ObjSocket), OBJ_SOCKET);
    if (!sock) return NULL;

    sock->fd = fd;
    sock->type = type;
    sock->is_connected = 0;
    sock->is_listening = 0;
    sock->is_nonblocking = 0;
    sock->last_error = 0;
    sock->tls_ssl = NULL;
    sock->tls_ctx = NULL;

    return sock;
}

// 检查 socket 是否有效
static inline int socket_is_valid(ObjSocket* sock) {
    return sock && sock->fd != INVALID_SOCKET_FD;
}

// ★ 2026-11-14：**参数合法性检查**（此前都是静默截断 / 静默成功）
//
//   ① 端口：原来直接 `htons((short)port)` ⇒ 99999 被截成 34463，bind/connect "成功"，
//      但目标端口根本不是用户写的那个 ✗。合法范围 0..65535（listen 的 0 = 系统分配）。
//   ② 地址：listen/udp_bind 原来**忽略 inet_pton 返回值** ⇒ "localhost" 或拼错的地址
//      会被当成 0.0.0.0（INADDR_ANY）并 bind 成功 —— 用户以为只监听某地址，
//      实际监听所有网卡 ✗。解析不出来就报错（DNS 能查到就照常放行）。
static int socket_check_port(int port, const char* api) {
    if (port >= 0 && port <= 65535) return 1;
    char msg[192];
    snprintf(msg, sizeof(msg), "%s: 端口 %d 超出范围（合法 0..65535）", api, port);
    native_throw_error(msg);
    return 0;
}

static int socket_resolve_host(const char* host, struct sockaddr_in* addr, const char* api) {
    if (strcmp(host, "0.0.0.0") == 0) {
        addr->sin_addr.s_addr = INADDR_ANY;
        return 1;
    }
    if (inet_pton(AF_INET, host, &addr->sin_addr) > 0) return 1;
    struct hostent* he = gethostbyname(host);
    if (he && he->h_addr_list[0]) {
        memcpy(&addr->sin_addr, he->h_addr_list[0], he->h_length);
        return 1;
    }
    char msg[256];
    snprintf(msg, sizeof(msg),
             "%s: 地址 '%s' 无法解析（既不是 IPv4 字面量，DNS 也查不到）", api, host);
    native_throw_error(msg);
    return 0;
}

// ============================================================================
// 实例方法实现（self 是第一个参数）
// ============================================================================

/* sock.arecv(max_bytes) -> Future (异步接收，await 后返回 string|null) */
static Value socket_arecv_func(int argc, Value* args) {
    (void)argc;
    ObjSocket* sock = (ObjSocket*)val_as_obj(args[0]);
    int max_bytes = val_as_int(args[1]);

    if (!socket_is_valid(sock)) return val_null();

    // ★ 2026-11-14：**先判"在不在 async 里"**。原来 `is_connected` 的早退排在它前面
    //   ⇒ 对监听 socket（is_connected 恒 false）调 arecv 时静默返回 null，
    //   根本走不到"只能在 async 函数中使用"这条报错（实测 exit=0、打印 f=null）✗
    ObjCoroutine* co = vm_current_coroutine();
    if (!co) {
        native_throw_error("arecv 只能在 async 函数中使用");
        return val_null();
    }

    if (sock->type == SOCKET_TYPE_TCP) {
        if (sock->is_listening) {
            native_throw_error("arecv: 这是监听 socket —— 请先用 aaccept() 拿到连接，再对连接收数据");
            return val_null();
        }
        if (!sock->is_connected) {
            native_throw_error("arecv: 这个 socket 还没连接（aconnect 失败 / 还没建立）—— 先 await sockets.aconnect(...) 成功再收");
            return val_null();
        }
    }

    // ★ 2027-01-01：已包 TLS 的 socket 也支持 arecv —— poll 里走 tls_poll_recv
    //   （SSL_read 非阻塞推进；SSL 解密缓冲里有数据时立即完成，不再抛错）

    if (max_bytes <= 0) {
        // 同 recv：不静默改成 1024（见 recv 处的说明）
        native_throw_error("arecv: max_bytes 必须大于 0（传 0 / 负数会被当成读取上限 ⇒ 没数据时一直等待）");
        return val_null();
    }
    if (max_bytes > 65536) max_bytes = 65536;

    // 设置非阻塞
    if (!sock->is_nonblocking) {
        #ifdef _WIN32
        u_long mode = 1;
        ioctlsocket(sock->fd, FIONBIO, &mode);
        #else
        int flags = fcntl(sock->fd, F_GETFL, 0);
        if (flags != -1) fcntl(sock->fd, F_SETFL, flags | O_NONBLOCK);
        #endif
        sock->is_nonblocking = 1;
    }

    char* buffer = (char*)malloc(max_bytes);
    if (!buffer) return val_null();

    ObjFuture* future = future_new();
    future->waiter = co;
    // GC 写屏障：Future 可能已晋升老年代而协程是新分配的年轻代对象
    gc_write_barrier_obj((Object*)future, (Object*)co);

    if (async_add(sock, future, ASYNC_OP_RECV, buffer, max_bytes, 0) != 0) {
        free(buffer);
        native_throw_error("注册异步 I/O 失败（可能已达上限）");
        return val_null();
    }

    co->waiting_for = future;
    // GC 写屏障：协程可能已晋升老年代而 Future 是新分配的年轻代对象
    gc_write_barrier_obj((Object*)co, (Object*)future);
    return val_obj((Object*)future);
}

/* sock.aaccept() -> Future (异步接受连接，await 后返回 Socket|null) */
static Value socket_aaccept_func(int argc, Value* args) {
    (void)argc;
    ObjSocket* sock = (ObjSocket*)val_as_obj(args[0]);

    if (!socket_is_valid(sock)) return val_null();

    // ★ 2026-11-14：与 arecv 同口径 —— 先判"在不在 async 里"，再判 socket 状态
    //   （原来"不是监听 socket"的早退在协程检查前面 ⇒ 在 async 外误用会静默 null）
    ObjCoroutine* co = vm_current_coroutine();
    if (!co) {
        native_throw_error("aaccept 只能在 async 函数中使用");
        return val_null();
    }
    if (!sock->is_listening) {
        native_throw_error("aaccept: 这个 socket 不是监听 socket —— 请先 sockets.listen(host, port)");
        return val_null();
    }

    // 设置非阻塞
    if (!sock->is_nonblocking) {
        #ifdef _WIN32
        u_long mode = 1;
        ioctlsocket(sock->fd, FIONBIO, &mode);
        #else
        int flags = fcntl(sock->fd, F_GETFL, 0);
        if (flags != -1) fcntl(sock->fd, F_SETFL, flags | O_NONBLOCK);
        #endif
        sock->is_nonblocking = 1;
    }

    ObjFuture* future = future_new();
    future->waiter = co;
    // GC 写屏障：Future 可能已晋升老年代而协程是新分配的年轻代对象
    gc_write_barrier_obj((Object*)future, (Object*)co);

    if (async_add(sock, future, ASYNC_OP_ACCEPT, NULL, 0, 0) != 0) {
        native_throw_error("注册异步 I/O 失败（可能已达上限）");
        return val_null();
    }

    co->waiting_for = future;
    // GC 写屏障：协程可能已晋升老年代而 Future 是新分配的年轻代对象
    gc_write_barrier_obj((Object*)co, (Object*)future);
    return val_obj((Object*)future);
}

/* sockets.aconnect(host, port) -> Future（TH17，2026-10-20）
 *   async 函数里 `var c = await sockets.aconnect(h, p)` ⇒ Socket|null
 *   为什么需要：`sockets.connect` 是**阻塞**调用，在协程里会把整个事件循环卡住
 *   （高并发客户端会被串行化甚至死锁）。这里走非阻塞 connect + select 可写 + SO_ERROR。
 */
static Value sockets_aconnect_func(int argc, Value* args) {
    (void)argc;
    if (!init_sockets()) return val_null();

    ObjCoroutine* co = vm_current_coroutine();
    if (!co) {
        native_throw_error("sockets.aconnect 只能在 async 函数中使用");
        return val_null();
    }

    ObjString* host = (ObjString*)val_as_obj(args[0]);
    int port = val_as_int(args[1]);
    if (!socket_check_port(port, "sockets.aconnect")) return val_null();

    socket_fd_t fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == INVALID_SOCKET_FD) return val_null();

    // 地址解析（与 sockets.connect 同口径）
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((short)port);
    if (inet_pton(AF_INET, host->chars, &addr.sin_addr) <= 0) {
        struct hostent* he = gethostbyname(host->chars);
        if (!he || !he->h_addr_list[0]) {
            CLOSE_SOCKET(fd);
            return val_null();
        }
        memcpy(&addr.sin_addr, he->h_addr_list[0], he->h_length);
    }

    // 非阻塞
#ifdef _WIN32
    u_long mode = 1;
    ioctlsocket(fd, FIONBIO, &mode);
#else
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags != -1) fcntl(fd, F_SETFL, flags | O_NONBLOCK);
#endif

    ObjSocket* sock = create_socket_obj(fd, SOCKET_TYPE_TCP);
    if (!sock) {
        CLOSE_SOCKET(fd);
        return val_null();
    }
    sock->is_nonblocking = 1;

    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR_VAL) {
        int err = GET_ERROR();
#ifdef _WIN32
        int pending = (err == WSAEWOULDBLOCK || err == WSAEINPROGRESS || err == WSAEALREADY);
#else
        int pending = (err == EINPROGRESS || err == EWOULDBLOCK || err == EALREADY);
#endif

        if (!pending) {
            // 立即失败（拒绝/不可达）：给一个已完成的 null Future，别让调用方白等
            sock->last_error = err;
            CLOSE_SOCKET(fd);
            sock->fd = INVALID_SOCKET_FD;
            ObjFuture* failed = future_new();
            future_complete(failed, val_null());
            return val_obj((Object*)failed);
        }

        ObjFuture* future = future_new();
        future->waiter = co;
        gc_write_barrier_obj((Object*)future, (Object*)co);
        if (async_add(sock, future, ASYNC_OP_CONNECT, NULL, 0, 0) != 0) {
            CLOSE_SOCKET(fd);
            sock->fd = INVALID_SOCKET_FD;
            native_throw_error("注册异步 connect 失败");
            return val_null();
        }
        co->waiting_for = future;
        gc_write_barrier_obj((Object*)co, (Object*)future);
        return val_obj((Object*)future);
    }

    // 立即连上（本机回环常见）：返回已完成 Future
    sock->is_connected = 1;
    ObjFuture* future = future_new();
    future_complete(future, val_obj((Object*)sock));
    return val_obj((Object*)future);
}

/* sock.send(data) -> bool
 * 注意：发送空字符串("")是合法的无操作（返回 true），
 * 但不会导致对端 arecv() 被唤醒。TCP 层面不发送零长度段。
 * 如果需要确保对端感知到事件，请发送至少 1 字节数据。
 */
/* sock.send(data[, timeoutMs]) -> bool
   ★ 2027-01-01：可选第二参数 = 本次调用的显式超时（毫秒）。
     > 0：发送遇到 would-block 时用 select 等可写到截止时刻，超时返回 false
         （覆盖"非阻塞 socket 自旋 10 万次"的旧口径——显式给了超时就按超时来）；
     <= 0 / 未传：维持原行为（阻塞 socket 永等、非阻塞自旋重试）。 */
static Value socket_send_func(int argc, Value* args) {
    (void)argc;
    ObjSocket* sock = (ObjSocket*)val_as_obj(args[0]);
    ObjString* data = (ObjString*)val_as_obj(args[1]);
    int timeout_ms = (argc >= 3 && val_is_int(args[2])) ? (int)val_as_int(args[2]) : -1;

    if (!socket_is_valid(sock)) return val_bool(false);

    if (sock->type == SOCKET_TYPE_TCP && !sock->is_connected) {
        return val_bool(false);
    }

    /* 空字符串优化：跳过系统调用 */
    if (data->len == 0) {
        return val_bool(true);
    }

    /* ★ 2026-12-31：已用 tls 包过的 socket 走 SSL_write（src/module/tls/tls.c） */
    if (sock->tls_ssl) {
        return tls_socket_send(sock, data, timeout_ms);
    }

    /* ★ 2026-10-17：**必须循环发完** —— send() 在 TCP 上只保证"写进去一部分"，
     *   原来单次调用 + 忽略返回值 ⇒ 大响应（静态文件、图片、几十 KB 的 HTML）
     *   会被**静默截断**，而调用方拿到 true 完全看不出来 ✗
     *   （实测：HTTP 服务器发 1MB 文件，客户端只收到前几十 KB）
     *   现在：EINTR 重试、EWOULDBLOCK 有限重试（非阻塞 socket 不会被卡死）、
     *   其余错误置 last_error 并返回 false。
     *   ★ 2027-01-01：timeout_ms > 0 时 EWOULDBLOCK 改为 select 等可写到截止时刻。 */
    int64_t deadline = timeout_ms > 0 ? tls_now_ms() + timeout_ms : -1;
    int total = 0;
    int len = (int)data->len;
    int spins = 0;
    while (total < len) {
        int sent = send(sock->fd, data->chars + total, len - total, 0);
        if (sent == SOCKET_ERROR_VAL) {
            int err = GET_ERROR();
#ifdef _WIN32
            if (err == WSAEINTR) continue;
            if (err == WSAEWOULDBLOCK) {
#else
            if (err == EINTR) continue;
            if (err == EAGAIN || err == EWOULDBLOCK) {
#endif
                if (timeout_ms > 0) {
                    /* 显式超时：等可写到截止时刻（TLS 之外也统一口径） */
                    if (tls_fd_wait_deadline(sock->fd, deadline) != 1) {
                        sock->last_error =
#ifdef _WIN32
                            WSAETIMEDOUT;
#else
                            ETIMEDOUT;
#endif
                        return val_bool(false);
                    }
                    continue;
                }
                /* 非阻塞 socket：让出后重试（有上限，避免死循环） */
                spins++;
                if (spins > 100000) {
                    sock->last_error = err;
                    return val_bool(false);
                }
                continue;
            }
            sock->last_error = err;
            return val_bool(false);
        }
        if (sent == 0) {
            sock->last_error = 0;
            return val_bool(false);   /* 对端已关闭 */
        }
        total += sent;
    }
    return val_bool(true);
}

/* sock.recv(max_bytes[, timeoutMs]) -> string|null
   ★ 2027-01-01：可选第二参数 = 本次调用的显式超时（毫秒）。
     > 0：先 select 等可读到截止时刻，到点没数据按"超时"返回 null（last_error = 超时码）；
     <= 0 / 未传：维持原行为（阻塞 socket 听 SO_RCVTIMEO、非阻塞立即返回 null）。 */
static Value socket_recv_func(int argc, Value* args) {
    (void)argc;
    ObjSocket* sock = (ObjSocket*)val_as_obj(args[0]);
    int max_bytes = val_as_int(args[1]);
    int timeout_ms = (argc >= 3 && val_is_int(args[2])) ? (int)val_as_int(args[2]) : -1;

    if (!socket_is_valid(sock)) return val_null();

    // ★ 2026-11-14：TCP 上 recv 的两种**必然误用**不再静默给 null（与"对端关闭"分不开）
    if (sock->type == SOCKET_TYPE_TCP) {
        if (sock->is_listening) {
            native_throw_error("recv: 这是监听 socket —— 请先用 accept()/aaccept() 拿到连接再收数据");
            return val_null();
        }
        if (!sock->is_connected) {
            native_throw_error("recv: socket 未连接（connect 失败 / 还没建立）");
            return val_null();
        }
    }

    // ★ 2026-11-16：`max_bytes <= 0` 不再**静默改成 1024**。
    //   实测 `peer.recv(0)` / `peer.recv(-5)` 会被悄悄当成 1024 ⇒ 无数据时**阻塞**
    //   （没有 set_timeout 就是永久卡死，看起来像"对端没发数据"）。参数写错要当场说。
    if (max_bytes <= 0) {
        native_throw_error("recv: max_bytes 必须大于 0"
                           "（传 0 / 负数会被当成读取上限 ⇒ 没数据时一直阻塞）");
        return val_null();
    }
    // 上限保留静默夹取：这是防"一次 malloc 64MB"的保护，不是参数写错
    if (max_bytes > 65536) max_bytes = 65536;

    /* ★ 2026-12-31：已用 tls 包过的 socket 走 SSL_read（超时/非阻塞语义同明文 recv） */
    if (sock->tls_ssl) {
        return tls_socket_recv(sock, max_bytes, timeout_ms);
    }

    /* ★ 2027-01-01：显式超时 —— 等可读到截止时刻再 recv（阻塞/非阻塞 socket 统一口径） */
    if (timeout_ms > 0) {
        int64_t deadline = tls_now_ms() + timeout_ms;
        if (tls_fd_wait_deadline(sock->fd, deadline) != 1) {
            sock->last_error =
#ifdef _WIN32
                WSAETIMEDOUT;
#else
                ETIMEDOUT;
#endif
            return val_null();
        }
    }

    char* buffer = (char*)malloc(max_bytes + 1);
    if (!buffer) return val_null();

    int received = recv(sock->fd, buffer, max_bytes, 0);

    if (received <= 0) {
        // 在非阻塞模式下，EWOULDBLOCK/EAGAIN 表示没有数据可读
        if (received < 0) {
            int err = GET_ERROR();
            sock->last_error = err;
#ifdef _WIN32
            if (err == WSAEWOULDBLOCK) {
#else
            if (err == EAGAIN || err == EWOULDBLOCK) {
#endif
                free(buffer);
                return val_null();  // 非阻塞模式下无数据
            }
        }
        free(buffer);
        return val_null();
    }

    buffer[received] = '\0';
    ObjString* result = str_copy(buffer, received);
    free(buffer);

    return val_obj((Object*)result);
}

/* sock.fd() -> int
   2026-10-20：把底层 fd 暴露成**整数**，用于跨线程交接。
   为什么需要：`Socket` 对象不能跨线程传递（它在创建者的 GC 堆上），
   而"线程池处理连接"必须先能把连接交给别的线程 ⇒ 传 fd，由对方 `from_fd` 重新包装 ✓ */
static Value socket_fd_getter(int argc, Value* args) {
    (void)argc;
    if (!val_is_obj(args[0]) || val_as_obj(args[0])->type != OBJ_SOCKET) return val_int(-1);
    ObjSocket* sock = (ObjSocket*)val_as_obj(args[0]);
    return val_int((int64_t)sock->fd);
}

/* sock.detach() -> int
   交出 fd **所有权**：原 Socket 立刻失效（fd = INVALID）⇒ 之后不再 close 它，
   由 `sockets.from_fd(fd)` 造出的新 Socket 负责关闭。
   为什么必须有它：只调 `fd()` 拿数字、又让原对象被 GC ⇒ 两边都 close 同一个 fd ✗
   ★ 2026-12-31：TLS 状态不能随 fd 交接（SSL 句柄绑定在本对象上）⇒ 先释放再交出明文 fd；
     要跨线程做 TLS，正确做法是传**明文 fd**，在目标线程 `from_fd` 后再 `tls.server/client`。 */
static Value socket_detach_func(int argc, Value* args) {
    (void)argc;
    if (!val_is_obj(args[0]) || val_as_obj(args[0])->type != OBJ_SOCKET) return val_int(-1);
    ObjSocket* sock = (ObjSocket*)val_as_obj(args[0]);
    if (sock->tls_ssl || sock->tls_ctx) {
        tls_socket_free_handles(sock->tls_ssl, sock->tls_ctx);
        sock->tls_ssl = NULL;
        sock->tls_ctx = NULL;
    }
    int64_t fd = (int64_t)sock->fd;
    sock->fd = INVALID_SOCKET_FD;
    sock->is_connected = 0;
    sock->is_listening = 0;
    return val_int(fd);
}

/* sockets.from_fd(fd) -> Socket|null（与 sock.detach() 配对：所有权交给新对象 ⇒ 新对象负责 close） */
static Value socket_from_fd_func(int argc, Value* args) {
    if (argc < 1 || !val_is_int(args[0])) return val_null();
    int64_t v = val_as_int(args[0]);
    if (v < 0) return val_null();
    ObjSocket* sock = create_socket_obj((socket_fd_t)v, SOCKET_TYPE_TCP);
    if (!sock) return val_null();
    sock->is_connected = 1;
    return val_obj((Object*)sock);
}

/* sock.close() -> null */
static Value socket_close_func(int argc, Value* args) {
    (void)argc;
    ObjSocket* sock = (ObjSocket*)val_as_obj(args[0]);

    /* ★ 2026-12-31：TLS socket 先发 close_notify 并释放 SSL/SSL_CTX（在关 fd 之前） */
    if (sock->tls_ssl || sock->tls_ctx) {
        tls_socket_close(sock);
    }

    if (sock->fd != INVALID_SOCKET_FD) {
        CLOSE_SOCKET(sock->fd);
        sock->fd = INVALID_SOCKET_FD;
    }

    sock->is_connected = 0;
    sock->is_listening = 0;

    return val_null();
}

/* sock.accept() -> Socket|null */
static Value socket_accept_func(int argc, Value* args) {
    (void)argc;
    ObjSocket* server = (ObjSocket*)val_as_obj(args[0]);

    if (!socket_is_valid(server)) return val_null();
    if (server->type != SOCKET_TYPE_TCP || !server->is_listening) {
        return val_null();
    }

    struct sockaddr_in client_addr;
    socklen_t addr_len = sizeof(client_addr);

    socket_fd_t client_fd = accept(server->fd, (struct sockaddr*)&client_addr, &addr_len);

    if (client_fd == INVALID_SOCKET_FD) {
        return val_null();
    }

    // 创建客户端 socket 对象
    ObjSocket* client = create_socket_obj(client_fd, SOCKET_TYPE_TCP);
    if (!client) {
        CLOSE_SOCKET(client_fd);
        return val_null();
    }

    client->is_connected = 1;
    return val_obj((Object*)client);
}

/* sock.sendto(data, addr, port) -> bool
 * 注意：UDP 发送空字符串会发送 0 字节数据报，对端 recvfrom 会返回空字符串。
 * TCP 模式下 sendto 不是有效操作。
 */
static Value socket_sendto_func(int argc, Value* args) {
    (void)argc;
    ObjSocket* sock = (ObjSocket*)val_as_obj(args[0]);
    ObjString* data = (ObjString*)val_as_obj(args[1]);
    ObjString* addr_str = (ObjString*)val_as_obj(args[2]);
    int port = val_as_int(args[3]);

    if (!socket_is_valid(sock)) return val_bool(false);

    /* 空数据优化：UDP 空数据报 */
    if (data->len == 0) {
        /* UDP 允许发送空数据报 */
        if (sock->type != SOCKET_TYPE_UDP) {
            return val_bool(false);
        }
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    if (!socket_check_port(port, "sock.sendto")) return val_bool(false);
    addr.sin_port = htons((short)port);
    if (!socket_resolve_host(addr_str->chars, &addr, "sock.sendto")) return val_bool(false);

    int sent = sendto(sock->fd, data->chars, (int)data->len, 0,
                      (struct sockaddr*)&addr, sizeof(addr));

    if (sent == SOCKET_ERROR_VAL) {
        sock->last_error = GET_ERROR();
        return val_bool(false);
    }
    return val_bool(true);
}

/* sock.recvfrom(max_bytes) -> [data, addr, port]|null */
static Value socket_recvfrom_func(int argc, Value* args) {
    (void)argc;
    ObjSocket* sock = (ObjSocket*)val_as_obj(args[0]);
    int max_bytes = val_as_int(args[1]);

    if (!socket_is_valid(sock)) return val_null();

    if (max_bytes <= 0) {
        // 同 recv：不静默改成 1024（见 recv 处的说明）
        native_throw_error("recvfrom: max_bytes 必须大于 0（传 0 / 负数会被当成读取上限 ⇒ 没数据时一直阻塞）");
        return val_null();
    }
    if (max_bytes > 65536) max_bytes = 65536;

    char* buffer = (char*)malloc(max_bytes + 1);
    if (!buffer) return val_null();

    struct sockaddr_in from_addr;
    socklen_t addr_len = sizeof(from_addr);

    int received = recvfrom(sock->fd, buffer, max_bytes, 0,
                            (struct sockaddr*)&from_addr, &addr_len);

    if (received <= 0) {
        // 处理非阻塞模式
        if (received < 0) {
            int err = GET_ERROR();
            sock->last_error = err;
#ifdef _WIN32
            if (err == WSAEWOULDBLOCK) {
#else
            if (err == EAGAIN || err == EWOULDBLOCK) {
#endif
                free(buffer);
                return val_null();
            }
        }
        free(buffer);
        return val_null();
    }

    buffer[received] = '\0';

    // 创建返回数组 [data, addr, port]
    ObjArray* arr = (ObjArray*)gc_alloc(sizeof(ObjArray), OBJ_ARRAY);
    if (!arr) {
        free(buffer);
        return val_null();
    }

    arr->count = 3;
    arr->capacity = 3;
    arr->elements = (Value*)malloc(3 * sizeof(Value));

    if (!arr->elements) {
        free(buffer);
        return val_null();
    }

    // 数据
    ObjString* data = str_copy(buffer, received);
    arr->elements[0] = val_obj((Object*)data);
    gc_write_barrier((Object*)arr, arr->elements[0]);

    // 地址
    char addr_buf[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &from_addr.sin_addr, addr_buf, sizeof(addr_buf));
    ObjString* addr = str_copy(addr_buf, strlen(addr_buf));
    arr->elements[1] = val_obj((Object*)addr);
    gc_write_barrier((Object*)arr, arr->elements[1]);

    // 端口
    arr->elements[2] = val_int(ntohs(from_addr.sin_port));

    free(buffer);
    return val_obj((Object*)arr);
}

/* sock.set_nonblocking(nonblocking) -> bool */
static Value socket_set_nonblocking_func(int argc, Value* args) {
    (void)argc;
    ObjSocket* sock = (ObjSocket*)val_as_obj(args[0]);

    int nonblocking = 0;
    if (val_is_bool(args[1])) {
        nonblocking = val_as_bool(args[1]);
    } else {
        nonblocking = val_as_int(args[1]);
    }

    if (!socket_is_valid(sock)) {
        return val_bool(false);
    }

#ifdef _WIN32
    u_long mode = nonblocking ? 1 : 0;
    int result = ioctlsocket(sock->fd, FIONBIO, &mode);
#else
    int flags = fcntl(sock->fd, F_GETFL, 0);
    if (flags < 0) return val_bool(false);

    if (nonblocking) {
        flags |= O_NONBLOCK;
    } else {
        flags &= ~O_NONBLOCK;
    }
    int result = fcntl(sock->fd, F_SETFL, flags);
#endif

    if (result == 0) {
        sock->is_nonblocking = nonblocking ? 1 : 0;
    }

    return val_bool(result == 0);
}

/* sock.peer_addr() -> string|null  获取对端IP地址 */
static Value socket_peer_addr_func(int argc, Value* args) {
    (void)argc;
    ObjSocket* sock = (ObjSocket*)val_as_obj(args[0]);

    if (!socket_is_valid(sock)) return val_null();

    struct sockaddr_in addr;
    socklen_t addr_len = sizeof(addr);

    if (getpeername(sock->fd, (struct sockaddr*)&addr, &addr_len) != 0) {
        sock->last_error = GET_ERROR();
        return val_null();
    }

    char buf[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &addr.sin_addr, buf, sizeof(buf));
    return val_obj((Object*)str_copy(buf, (int)strlen(buf)));
}

/* sock.peer_port() -> int|null  获取对端端口 */
static Value socket_peer_port_func(int argc, Value* args) {
    (void)argc;
    ObjSocket* sock = (ObjSocket*)val_as_obj(args[0]);

    if (!socket_is_valid(sock)) return val_null();

    struct sockaddr_in addr;
    socklen_t addr_len = sizeof(addr);

    if (getpeername(sock->fd, (struct sockaddr*)&addr, &addr_len) != 0) {
        sock->last_error = GET_ERROR();
        return val_null();
    }

    return val_int(ntohs(addr.sin_port));
}

/* sock.local_addr() -> string|null  获取本地IP地址 */
static Value socket_local_addr_func(int argc, Value* args) {
    (void)argc;
    ObjSocket* sock = (ObjSocket*)val_as_obj(args[0]);

    if (!socket_is_valid(sock)) return val_null();

    struct sockaddr_in addr;
    socklen_t addr_len = sizeof(addr);

    if (getsockname(sock->fd, (struct sockaddr*)&addr, &addr_len) != 0) {
        sock->last_error = GET_ERROR();
        return val_null();
    }

    char buf[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &addr.sin_addr, buf, sizeof(buf));
    return val_obj((Object*)str_copy(buf, (int)strlen(buf)));
}

/* sock.local_port() -> int|null  获取本地端口 */
static Value socket_local_port_func(int argc, Value* args) {
    (void)argc;
    ObjSocket* sock = (ObjSocket*)val_as_obj(args[0]);

    if (!socket_is_valid(sock)) return val_null();

    struct sockaddr_in addr;
    socklen_t addr_len = sizeof(addr);

    if (getsockname(sock->fd, (struct sockaddr*)&addr, &addr_len) != 0) {
        sock->last_error = GET_ERROR();
        return val_null();
    }

    return val_int(ntohs(addr.sin_port));
}

/* sock.error() -> int  获取最后一次错误码 */
static Value socket_error_func(int argc, Value* args) {
    (void)argc;
    ObjSocket* sock = (ObjSocket*)val_as_obj(args[0]);
    return val_int(sock->last_error);
}

/* sock.shutdown(how) -> bool  优雅关闭连接
   how: 0=关闭读取端, 1=关闭写入端, 2=关闭两端 */
static Value socket_shutdown_func(int argc, Value* args) {
    (void)argc;
    ObjSocket* sock = (ObjSocket*)val_as_obj(args[0]);
    int how = val_as_int(args[1]);

    if (!socket_is_valid(sock)) return val_bool(false);

    /* ★ 2026-12-31：TLS socket 先发 close_notify（best effort），再按原逻辑 shutdown fd */
    if (sock->tls_ssl) {
        tls_socket_shutdown(sock, how);
    }

    // 限制 how 值范围
    if (how < 0) how = 0;
    if (how > 2) how = 2;

    int result = shutdown(sock->fd, how);
    if (result != 0) {
        sock->last_error = GET_ERROR();
        return val_bool(false);
    }

    return val_bool(true);
}

/* sock.set_timeout(ms) -> bool  设置收发超时（毫秒） */
static Value socket_set_timeout_func(int argc, Value* args) {
    (void)argc;
    ObjSocket* sock = (ObjSocket*)val_as_obj(args[0]);
    int timeout_ms = val_as_int(args[1]);

    if (!socket_is_valid(sock)) return val_bool(false);

#ifdef _WIN32
    DWORD tv = (DWORD)timeout_ms;
#else
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
#endif

    int rcv_result = setsockopt(sock->fd, SOL_SOCKET, SO_RCVTIMEO,
                                (const char*)&tv, sizeof(tv));
    int snd_result = setsockopt(sock->fd, SOL_SOCKET, SO_SNDTIMEO,
                                (const char*)&tv, sizeof(tv));

    if (rcv_result != 0 || snd_result != 0) {
        sock->last_error = GET_ERROR();
        return val_bool(false);
    }

    return val_bool(true);
}

/* sockets.resolve(host) -> string|null  DNS解析，返回IP地址 */
static Value sockets_resolve_func(int argc, Value* args) {
    (void)argc;

    if (!init_sockets()) return val_null();

    ObjString* host = (ObjString*)val_as_obj(args[0]);

    struct hostent* he = gethostbyname(host->chars);
    if (!he || !he->h_addr_list[0]) {
        return val_null();
    }

    struct in_addr addr;
    memcpy(&addr, he->h_addr_list[0], sizeof(addr));

    char buf[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &addr, buf, sizeof(buf));
    return val_obj((Object*)str_copy(buf, (int)strlen(buf)));
}

/* sockets.select(sockets_array, timeout_ms) -> array (模块级静态方法) */
static Value sockets_select_func(int argc, Value* args) {
    (void)argc;
    ObjArray* socks_arr = (ObjArray*)val_as_obj(args[0]);
    int timeout_ms = val_as_int(args[1]);

    if (socks_arr->count == 0) {
        return val_obj((Object*)socks_arr);
    }

    fd_set readfds;
    FD_ZERO(&readfds);

#ifndef _WIN32
    socket_fd_t max_fd = 0;
#endif

    // 将所有 socket 加入集合
    //   ⚠ 上限 FD_SETSIZE：
    //     · Windows 的 fd_set 是定长数组，超了会越界写栈（TH14）⇒ 用**个数**判
    //     · POSIX 的 fd_set 是位图，FD_SET(fd) 直接按 fd **数值**定位 ⇒ fd >= FD_SETSIZE
    //       一样越界写栈（2026-11-30 修：此前只判个数，fd 很大时仍然轰在栈上）
    //   ★ 2027-01-01：TLS socket 的解密缓冲（SSL_pending > 0）里有数据时，内核 fd 上
    //     可能暂时没有新字节 ⇒ select 永远不醒。这种 socket 直接视为"可读"，
    //     不进 fd_set（结果 = pending 的 + fd 就绪的）。
    char* is_pending = (char*)calloc((size_t)socks_arr->count, 1);
    int nset = 0;
    for (int i = 0; i < socks_arr->count; i++) {
        ObjSocket* sock = (ObjSocket*)val_as_obj(socks_arr->elements[i]);
        if (sock->fd == INVALID_SOCKET_FD) continue;
        if (tls_has_pending(sock)) {
            is_pending[i] = 1;
            continue;
        }
        if (sock->fd != INVALID_SOCKET_FD) {
#ifdef _WIN32
            if (nset >= FD_SETSIZE) break;
            nset++;   // ★ 2027-01-01：Windows 分支也要计数 —— 修复"select 恒被跳过"后，
                      //   不计数会让 nset 恒 0（原本只被当 FD_SETSIZE 上限用，从未生效）
#else
            if (sock->fd >= FD_SETSIZE) continue;
            nset++;
#endif
            FD_SET(sock->fd, &readfds);
#ifndef _WIN32
            if (sock->fd > max_fd) max_fd = sock->fd;
#endif
        }
    }

    // 设置超时
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;

    // 调用 select
    //   ★ 2027-01-01：nset == 0（全部是 TLS pending，没有可等 fd）时**跳过 select**——
    //   空 fd_set 的 select 恒返回 0 ⇒ 走"超时返回空"分支，把 pending 的 socket 丢了
    //   （实测 [TLS sock] pending=3 时 select 返回空数组 ✗）。
    if (nset > 0) {
#ifdef _WIN32
        int result = select(0, &readfds, NULL, NULL, &tv);
#else
        int result = select((int)(max_fd + 1), &readfds, NULL, NULL, &tv);
#endif

        if (result <= 0) {
            // 超时或无可用 socket，返回空数组
            if (is_pending) free(is_pending);
            ObjArray* empty = (ObjArray*)gc_alloc(sizeof(ObjArray), OBJ_ARRAY);
            if (empty) {
                empty->count = 0;
                empty->capacity = 0;
                empty->elements = NULL;
            }
            return val_obj((Object*)empty);
        }
    }

    // 创建结果数组（只包含可读的 socket）
    //   ★ 2026-11-30：容量按**入参个数**分配，而不是 select 返回的 result。
    //     result 是"就绪的**不同 fd** 个数"；同一 fd 在入参里出现多次时，
    //     下面会 push 多条 ⇒ 按 result 分配会**堆写越界**（实测 [s,s] 就绪时 count=2 > capacity=1）。
    ObjArray* result_arr = (ObjArray*)gc_alloc(sizeof(ObjArray), OBJ_ARRAY);
    if (!result_arr) return val_null();

    result_arr->count = 0;
    result_arr->capacity = socks_arr->count;
    result_arr->elements = (Value*)malloc(socks_arr->count * sizeof(Value));

    if (!result_arr->elements) {
        if (is_pending) free(is_pending);
        return val_null();
    }

    int idx = 0;
    for (int i = 0; i < socks_arr->count; i++) {
        ObjSocket* sock = (ObjSocket*)val_as_obj(socks_arr->elements[i]);
        if (sock->fd == INVALID_SOCKET_FD) continue;
        int readable = 0;
        if (is_pending && is_pending[i]) {
            readable = 1;   // SSL 解密缓冲有数据 ⇒ 直接可读
        }
#ifndef _WIN32
        else if (sock->fd >= FD_SETSIZE) {
            continue;       // 上面就没塞进集合，FD_ISSET 读它也是越界
        }
#endif
        if (!readable && FD_ISSET(sock->fd, &readfds)) {
            readable = 1;
        }
        if (readable) {
            result_arr->elements[idx++] = val_obj((Object*)sock);
            gc_write_barrier((Object*)result_arr, val_obj((Object*)sock));
        }
    }
    result_arr->count = idx;
    if (is_pending) free(is_pending);

    return val_obj((Object*)result_arr);
}

// ============================================================================
// 模块工厂函数
// ============================================================================

/* sockets.connect(host, port) -> Socket|null */
static Value sockets_connect_func(int argc, Value* args) {
    (void)argc;

    if (!init_sockets()) {
        return val_null();
    }

    ObjString* host = (ObjString*)val_as_obj(args[0]);
    int port = val_as_int(args[1]);
    if (!socket_check_port(port, "sockets.connect")) return val_null();

    // 创建 socket
    socket_fd_t fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == INVALID_SOCKET_FD) {
        return val_null();
    }

    // 解析地址
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((short)port);

    // 尝试解析 IP 地址
    if (inet_pton(AF_INET, host->chars, &addr.sin_addr) <= 0) {
        // 不是 IP 地址，尝试 DNS 解析
        struct hostent* he = gethostbyname(host->chars);
        if (!he || !he->h_addr_list[0]) {
            CLOSE_SOCKET(fd);
            return val_null();
        }
        memcpy(&addr.sin_addr, he->h_addr_list[0], he->h_length);
    }

    // 连接
    if (connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR_VAL) {
        CLOSE_SOCKET(fd);
        return val_null();
    }

    // 创建对象
    ObjSocket* sock = create_socket_obj(fd, SOCKET_TYPE_TCP);
    if (!sock) {
        CLOSE_SOCKET(fd);
        return val_null();
    }

    sock->is_connected = 1;
    return val_obj((Object*)sock);
}

/* sockets.listen(host, port) -> Socket|null */
static Value sockets_listen_func(int argc, Value* args) {
    (void)argc;

    if (!init_sockets()) {
        return val_null();
    }

    ObjString* host = (ObjString*)val_as_obj(args[0]);
    int port = val_as_int(args[1]);
    if (!socket_check_port(port, "sockets.listen")) return val_null();

    // 创建 socket
    socket_fd_t fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == INVALID_SOCKET_FD) {
        return val_null();
    }

    // 地址重用（★ 2026-11-16 平台分叉）
    //   POSIX：`SO_REUSEADDR` 只放行 **TIME_WAIT 复用**，与"正在监听"的端口冲突仍会
    //          EADDRINUSE ⇒ 安全，保留。
    //   Windows：`SO_REUSEADDR` 的语义完全不同 —— 它允许**抢占**一个已经在监听的端口
    //          （实测：同进程里对同一 host:port 再 listen 一次会**成功**，返回新 Socket，
    //           而原来那个 accept 永远等不到连接 ⇒ 服务静默"换主"，排查极难）。
    //          这里改设 `SO_EXCLUSIVEADDRUSE`：端口被占用 ⇒ bind 失败 ⇒ 按本文档既有
    //          口径返回 null（"失败返回 null"）。注意它会连 TIME_WAIT 也一并拒绝 ——
    //          这是 Windows 上换取"不静默抢占"的代价，必须知道。
#ifdef _WIN32
    {
        int exclusive = 1;
        if (setsockopt(fd, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                       (const char*)&exclusive, sizeof(exclusive)) != 0) {
            CLOSE_SOCKET(fd);
            return val_null();
        }
    }
#else
    {
        int reuse = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char*)&reuse, sizeof(reuse));
    }
#endif

    // 绑定地址
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((short)port);
    if (!socket_resolve_host(host->chars, &addr, "sockets.listen")) {
        CLOSE_SOCKET(fd);
        return val_null();
    }

    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR_VAL) {
        CLOSE_SOCKET(fd);
        return val_null();
    }

    // 开始监听
    if (listen(fd, SOMAXCONN) == SOCKET_ERROR_VAL) {
        CLOSE_SOCKET(fd);
        return val_null();
    }

    // 创建对象
    ObjSocket* sock = create_socket_obj(fd, SOCKET_TYPE_TCP);
    if (!sock) {
        CLOSE_SOCKET(fd);
        return val_null();
    }

    sock->is_listening = 1;
    return val_obj((Object*)sock);
}

/* sockets.udp_bind(host, port) -> Socket|null */
static Value sockets_udp_bind_func(int argc, Value* args) {
    (void)argc;

    if (!init_sockets()) {
        return val_null();
    }

    ObjString* host = (ObjString*)val_as_obj(args[0]);
    int port = val_as_int(args[1]);
    if (!socket_check_port(port, "sockets.udp_bind")) return val_null();

    // 创建 UDP socket
    socket_fd_t fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd == INVALID_SOCKET_FD) {
        return val_null();
    }

    // 绑定地址
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((short)port);
    if (!socket_resolve_host(host->chars, &addr, "sockets.udp_bind")) {
        CLOSE_SOCKET(fd);
        return val_null();
    }

    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) == SOCKET_ERROR_VAL) {
        CLOSE_SOCKET(fd);
        return val_null();
    }

    // 创建对象
    ObjSocket* sock = create_socket_obj(fd, SOCKET_TYPE_UDP);
    if (!sock) {
        CLOSE_SOCKET(fd);
        return val_null();
    }

    return val_obj((Object*)sock);
}

// ============================================================================
// 字节序转换函数
// ============================================================================

/* sockets.htons(host_short) -> int */
static Value sockets_htons_func(int argc, Value* args) {
    (void)argc;
    int host_short = val_as_int(args[0]);
    return val_int(htons((uint16_t)host_short));
}

/* sockets.htonl(host_long) -> int */
static Value sockets_htonl_func(int argc, Value* args) {
    (void)argc;
    // ★ 2026-11-30：按**无符号 32 位**返回（0..4294967295）。原来 `(int)` 强转 ⇒ 高位置 1 时
    //   返回负数（htons 无此问题）。Leno int 是 int48，装得下 32 位无符号，不该截成负数。
    uint32_t host_long = (uint32_t)val_as_int(args[0]);
    return val_int((int64_t)(uint32_t)htonl(host_long));
}

/* sockets.ntohs(net_short) -> int */
static Value sockets_ntohs_func(int argc, Value* args) {
    (void)argc;
    int net_short = val_as_int(args[0]);
    return val_int(ntohs((uint16_t)net_short));
}

/* sockets.ntohl(net_long) -> int */
static Value sockets_ntohl_func(int argc, Value* args) {
    (void)argc;
    // ★ 2026-11-30：同上，无符号 32 位返回，不再因高位置 1 变成负数。
    uint32_t net_long = (uint32_t)val_as_int(args[0]);
    return val_int((int64_t)(uint32_t)ntohl(net_long));
}

// ============================================================================
// 模块初始化
// ============================================================================

void sockets_init_module(void) {
    init_sockets();

    // 初始化实例方法表
    socket_init_methods();

    // =====================================================
    // 注册实例方法（Socket 对象上的方法）
    // 注意：方法函数的 arity 是包括 self 的实际参数个数
    // 注册时的 arity（第三个参数）是不包括 self 的参数个数
    // =====================================================


    /* sock.send(data[, timeoutMs]) -> bool（2027-01-01：可选 per-call 超时） */
    TypeKind send_params2[] = {TYPE_STRING, TYPE_INT};
    socket_register_method("send", make_native(socket_send_func, -1, "send"), TYPE_BOOL, TYPE_UNKNOWN, NATIVE_VARARG(1, 2, 2, send_params2, TYPE_INT));

    /* sock.recv(max_bytes[, timeoutMs]) -> string|null */
    TypeKind recv_params2[] = {TYPE_INT, TYPE_INT};
    socket_register_method("recv", make_native(socket_recv_func, -1, "recv"), TYPE_STRING, TYPE_UNKNOWN, NATIVE_VARARG(1, 2, 2, recv_params2, TYPE_INT));

    /* sock.fd() -> int（跨线程交接用；-1 = 已关闭） */
    socket_register_method("fd", make_native(socket_fd_getter, 1, "fd"), TYPE_INT, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));

    /* sock.detach() -> int（交出 fd 所有权，原对象失效） */
    socket_register_method("detach", make_native(socket_detach_func, 1, "detach"), TYPE_INT, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));

    /* sock.close() -> null */
    socket_register_method("close", make_native(socket_close_func, 1, "close"), TYPE_NULL, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));

    /* sock.accept() -> Socket|null */
    socket_register_method("accept", make_native(socket_accept_func, 1, "accept"), TYPE_SOCKET, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));

    /* sock.sendto(data, addr, port) -> bool */
    TypeKind sendto_params[] = {TYPE_STRING, TYPE_STRING, TYPE_INT};
    socket_register_method("sendto", make_native(socket_sendto_func, 4, "sendto"), TYPE_BOOL, TYPE_UNKNOWN, NATIVE_FIXED(sendto_params));

    /* sock.recvfrom(max_bytes) -> [data, addr, port]|null
       ★ 2026-11-30：返回类型原先错标成 TYPE_STRING —— 实际是**数组**（元素类型不齐：
         数据 string / 地址 string / 端口 int）⇒ 标成 Array[any]。错标会让静态类型把数组
         当字符串（`string t = sock.recvfrom(n)` 能编过），按编译期类型调字符串方法就出事。 */
    TypeKind recvfrom_params[] = {TYPE_INT};
    socket_register_method("recvfrom", make_native(socket_recvfrom_func, 2, "recvfrom"), TYPE_ARRAY, TYPE_ANY, NATIVE_FIXED(recvfrom_params));

    /* sock.set_nonblocking(nonblocking) -> bool */
    TypeKind set_nonblocking_params[] = {TYPE_BOOL};
    socket_register_method("set_nonblocking", make_native(socket_set_nonblocking_func, 2, "set_nonblocking"), TYPE_BOOL, TYPE_UNKNOWN, NATIVE_FIXED(set_nonblocking_params));

    /* sock.peer_addr() -> string|null */
    socket_register_method("peer_addr", make_native(socket_peer_addr_func, 1, "peer_addr"), TYPE_STRING, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));

    /* sock.peer_port() -> int|null */
    socket_register_method("peer_port", make_native(socket_peer_port_func, 1, "peer_port"), TYPE_INT, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));

    /* sock.local_addr() -> string|null */
    socket_register_method("local_addr", make_native(socket_local_addr_func, 1, "local_addr"), TYPE_STRING, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));

    /* sock.local_port() -> int|null */
    socket_register_method("local_port", make_native(socket_local_port_func, 1, "local_port"), TYPE_INT, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));

    /* sock.error() -> int */
    socket_register_method("error", make_native(socket_error_func, 1, "error"), TYPE_INT, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));

    /* sock.shutdown(how) -> bool */
    TypeKind shutdown_params[] = {TYPE_INT};
    socket_register_method("shutdown", make_native(socket_shutdown_func, 2, "shutdown"), TYPE_BOOL, TYPE_UNKNOWN, NATIVE_FIXED(shutdown_params));

    /* sock.set_timeout(ms) -> bool */
    TypeKind set_timeout_params[] = {TYPE_INT};
    socket_register_method("set_timeout", make_native(socket_set_timeout_func, 2, "set_timeout"), TYPE_BOOL, TYPE_UNKNOWN, NATIVE_FIXED(set_timeout_params));

    /* sock.arecv(max_bytes) -> Future (异步接收，在 async 函数中 await 得到 string|null) */
    TypeKind arecv_params[] = {TYPE_INT};
    socket_register_method("arecv", make_native(socket_arecv_func, 2, "arecv"), TYPE_FUTURE, TYPE_UNKNOWN, NATIVE_FIXED(arecv_params));

    /* sock.aaccept() -> Future (异步接受连接，在 async 函数中 await 得到 Socket|null) */
    socket_register_method("aaccept", make_native(socket_aaccept_func, 1, "aaccept"), TYPE_FUTURE, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));

    // =====================================================
    // 注册模块工厂方法（sockets.xxx）
    // =====================================================

    // TCP 客户端
    TypeKind connect_params[] = {TYPE_STRING, TYPE_INT};
    native_register_module_method("sockets", "connect", sockets_connect_func, &NATIVE_T_SOCKET, NATIVE_FIXED(connect_params));

    // 异步 connect（TH17）：只能 async 函数里 await；非阻塞 + select 可写 + SO_ERROR
    native_register_module_method("sockets", "aconnect", sockets_aconnect_func, &NATIVE_T_FUTURE, NATIVE_FIXED(connect_params));

    // TCP 服务器
    TypeKind listen_params[] = {TYPE_STRING, TYPE_INT};
    native_register_module_method("sockets", "listen", sockets_listen_func, &NATIVE_T_SOCKET, NATIVE_FIXED(listen_params));

    // UDP
    TypeKind udp_bind_params[] = {TYPE_STRING, TYPE_INT};
    native_register_module_method("sockets", "udp_bind", sockets_udp_bind_func, &NATIVE_T_SOCKET, NATIVE_FIXED(udp_bind_params));

    // 字节序转换函数
    TypeKind htons_params[] = {TYPE_INT};
    native_register_module_method("sockets", "htons", sockets_htons_func, &NATIVE_T_INT, NATIVE_FIXED(htons_params));

    TypeKind htonl_params[] = {TYPE_INT};
    native_register_module_method("sockets", "htonl", sockets_htonl_func, &NATIVE_T_INT, NATIVE_FIXED(htonl_params));

    TypeKind ntohs_params[] = {TYPE_INT};
    native_register_module_method("sockets", "ntohs", sockets_ntohs_func, &NATIVE_T_INT, NATIVE_FIXED(ntohs_params));

    TypeKind ntohl_params[] = {TYPE_INT};
    native_register_module_method("sockets", "ntohl", sockets_ntohl_func, &NATIVE_T_INT, NATIVE_FIXED(ntohl_params));

    // DNS 解析
    TypeKind resolve_params[] = {TYPE_STRING};
    native_register_module_method("sockets", "resolve", sockets_resolve_func, &NATIVE_T_STRING, NATIVE_FIXED(resolve_params));

    // select（模块级静态方法，不属于某个 socket 实例）
    // 返回**可读的那些 socket**（实现：遍历入参数组、把就绪的 push 进结果数组）⇒ 元素类型跟着入参走
    //   （关系型规格，v3.2.6）。原来标的是裸 `Array`（元素未指定）⇒ `select(socks)[0]` 是 any、要收窄。
    TypeKind select_params[] = {TYPE_ARRAY, TYPE_INT};
    native_register_module_method("sockets", "select", sockets_select_func, &NATIVE_T_ARR_ARG0_ELEM, NATIVE_FIXED(select_params));

    // 2026-10-20：fd 交接（Socket 对象不能跨线程，integer fd 可以）
    TypeKind from_fd_params[] = {TYPE_INT};
    native_register_module_method("sockets", "from_fd", socket_from_fd_func, &NATIVE_T_SOCKET, NATIVE_FIXED(from_fd_params));
}
