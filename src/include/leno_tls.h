#ifndef LENO_TLS_H
#define LENO_TLS_H

// ============================================================================
// 内置 tls 模块（src/module/tls/tls.c）与 sockets.c / gc.c 的接口
// ----------------------------------------------------------------------------
// 设计：TLS 状态（SSL* / SSL_CTX*）挂在 ObjSocket 上（见 leno_value.h 的 tls_ssl/tls_ctx）。
//   · sockets.c 在 send/recv/close/shutdown 里检测到 sock->tls_ssl != NULL 就转到这里；
//   · gc.c 在回收 Socket 时调 tls_socket_free_handles 释放句柄；
//   · 普通 socket 两个字段恒为 NULL ⇒ 所有分支都是"多一次指针判空"。
// 为什么这么接：sockets.c 的 Socket 对象已被 select / fd() / 语义层（TYPE_SOCKET）广泛使用，
//   把 TLS 做成 Socket 的"第二层传输"，Leno 里就能写：
//     Socket s = sockets.connect(ip, 443)
//     tls.client(s, host)            // 之后 s.send/s.recv 就是加密通道
//   不需要一套并行的 TlsSocket API，也不需要改类型系统。
// ============================================================================

#include "leno_types.h"
#include "leno_value.h"

#ifdef __cplusplus
extern "C" {
#endif

// sockets.c：已包 TLS 时替代 send/recv（返回类型与明文版本一致：bool / string|null）
//   timeout_ms：> 0 = 本次调用的显式超时（毫秒，超时按"无数据"口径返回）；
//               <= 0 = 沿用 socket 上的 SO_RCVTIMEO / SO_SNDTIMEO（set_timeout 口径）
Value tls_socket_send(ObjSocket* sock, ObjString* data, int timeout_ms);
Value tls_socket_recv(ObjSocket* sock, int max_bytes, int timeout_ms);
// sockets.c：close() 时先发 close_notify 并释放 SSL/SSL_CTX（不关 fd）
void  tls_socket_close(ObjSocket* sock);
// sockets.c：shutdown(how) 时发送 close_notify（best effort，不释放）
void  tls_socket_shutdown(ObjSocket* sock, int how);
// gc.c：Socket 被回收时释放句柄（普通 socket 传 NULL 直接返回）
void  tls_socket_free_handles(void* ssl, void* ctx);

// ---- 异步（asyncs）支持（2027-01-01）----
// sockets.c：把当前协程挂到一个 TLS 握手 Future 上（fd 切非阻塞并注册进异步 I/O 表）。
//   返回 Future；不在 async 函数里调用会抛错并返回 NULL。is_server：1 = SSL_accept。
ObjFuture* sockets_async_add_tls(ObjSocket* sock, int is_server);
// sockets_poll_async_io 在 fd 就绪时驱动：
//   握手：1 = 完成；0 = 还要等（WANT_READ/WANT_WRITE）；-1 = 失败（错误已写 lastError，
//         句柄由调用方释放）
int   tls_poll_handshake(ObjSocket* sock, int is_server);
//   异步 recv：1 = 拿到数据（*out_n）；0 = 还要等；-1 = 对端关闭/错误（future 给 null）
int   tls_poll_recv(ObjSocket* sock, char* buf, int max, int* out_n);
//   select 感知：SSL 解密缓冲里还有未取走的字节 ⇒ 不用等内核 fd 就有数据可读
int   tls_has_pending(ObjSocket* sock);
// fd 非阻塞切换（sockets.c 的 TLS 异步注册复用）
void  tls_fd_set_nonblocking(socket_fd_t fd, int on);
// 毫秒时钟 / 等待 fd 可读到截止时刻（sockets.c 的 per-call 超时复用）
//   tls_fd_wait_deadline：1 就绪 / 0 超时 / -1 错误
int64_t tls_now_ms(void);
int   tls_fd_wait_deadline(socket_fd_t fd, int64_t deadline_ms);

#ifdef __cplusplus
}
#endif

#endif // LENO_TLS_H
