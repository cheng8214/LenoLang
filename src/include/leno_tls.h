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
Value tls_socket_send(ObjSocket* sock, ObjString* data);
Value tls_socket_recv(ObjSocket* sock, int max_bytes);
// sockets.c：close() 时先发 close_notify 并释放 SSL/SSL_CTX（不关 fd）
void  tls_socket_close(ObjSocket* sock);
// sockets.c：shutdown(how) 时发送 close_notify（best effort，不释放）
void  tls_socket_shutdown(ObjSocket* sock, int how);
// gc.c：Socket 被回收时释放句柄（普通 socket 传 NULL 直接返回）
void  tls_socket_free_handles(void* ssl, void* ctx);

#ifdef __cplusplus
}
#endif

#endif // LENO_TLS_H
