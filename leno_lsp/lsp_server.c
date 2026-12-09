/**
 * LSP 服务器主程序
 * 管理服务器生命周期和消息循环
 */

#include "leno_lsp.h"
#include "../src/include/native.h"
#include "../src/include/module_ast_exports.h"
// 跨平台线程/互斥/条件变量（仓库既有抽象，见 src/platform/platform_thread.c）
#include "../src/include/platform_thread.h"
#include <signal.h>
// va_list / va_start（下面的 lsp_log 用）：此前靠其它头**间接**带入，换个包含顺序就炸
//   （实测 build_lsp.sh 里报 “unknown type name ‘va_list’”），显式包含才稳 ✓
#include <stdarg.h>

#ifdef _WIN32
#include <io.h>
#include <fcntl.h>
#endif

// Leno 需要的全局变量
int debugMode = 0;
int g_argc = 0;
char** g_argv = NULL;

// 「是否打包版运行」的标记：**每个入口自己定义一份**（main.c / vm_main.c / 这里）。
//   LSP 的 main() 在本文件（构建时排除了 src/main.c）⇒ 少这一份就会在链接期报
//   `undefined reference to g_packaged_mode`（dirs.c 的 script_dir() 要用它）。
//   LSP 进程永远不是"自己就是应用 exe"的打包版 ⇒ 恒 0（语义与 main.c 一致 ✓）
int g_packaged_mode = 0;

static volatile int running = 1;

// ==================== 收件箱：stdin 读取线程（★ 2026-12-07）====================
// 为什么要把"读"搬走（实测，不是理论）：
//   主线程在 analyze 一条消息期间不读 stdin。首次加载一个模块（如 SDL3）实测 1.7s；
//   对端（LenoIDE）的 `_pipe_write` 在 Windows 上是**阻塞 WriteFile**，而且就在 UI 线程上，
//   管道缓冲写满 ⇒ 对端界面线程当场死等。也就是说：**只要分析期间不读 stdin，就可能把客户端顶死**，
//   和"分析快不快"没有关系（快只是让它不容易发生）。
//   ⇒ stdin 的读取放独立线程，消息进内存队列；主线程只从队列取。队列满（64 条）才反压。
//
// ⚠ 只搬"读"。JSON 解析 / 编译器 / GC 仍然**单线程串行**执行 —— 编译器有大量全局状态
//   （errors/warnings、符号表 memo、GC 堆），并发 analyze 会互相踩；顺序处理才安全。
//   （并行分析的代价与做法见 docs 讨论：需要快照 + 线程池，先得把全局状态上下文化。）
#define LSP_INBOX_MAX 64

static char* s_inbox[LSP_INBOX_MAX];
static int s_inbox_head = 0;
static int s_inbox_count = 0;
static PlatformMutex s_inbox_mu;
static PlatformCondVar s_inbox_cv;
static int s_reader_eof = 0;
static int s_reader_stop = 0;
static int s_reader_started = 0;

// 读线程：只做"读一帧 → 入队"，不碰任何编译状态
static void* lsp_reader_main(void* arg) {
    (void)arg;
    for (;;) {
        platform_mutex_lock(&s_inbox_mu);
        int stop = s_reader_stop;
        platform_mutex_unlock(&s_inbox_mu);
        if (stop) break;

        char* msg = lsp_read_message(stdin);
        if (!msg) {
            if (feof(stdin)) {
                platform_mutex_lock(&s_inbox_mu);
                s_reader_eof = 1;
                platform_mutex_unlock(&s_inbox_mu);
                platform_cond_broadcast(&s_inbox_cv);
                break;
            }
            continue;                       // 读失败但还没 EOF：再试
        }

        platform_mutex_lock(&s_inbox_mu);
        // 队列满 ⇒ 等一下主线程取走（真反压；64 条 × 正常消息体，实际到不了）
        while (s_inbox_count >= LSP_INBOX_MAX && !s_reader_stop) {
            platform_cond_timedwait(&s_inbox_cv, &s_inbox_mu, 200);
        }
        if (s_reader_stop) {
            platform_mutex_unlock(&s_inbox_mu);
            free(msg);
            break;
        }
        s_inbox[(s_inbox_head + s_inbox_count) % LSP_INBOX_MAX] = msg;
        s_inbox_count++;
        platform_mutex_unlock(&s_inbox_mu);
        platform_cond_broadcast(&s_inbox_cv);
    }
    return NULL;
}

// 主线程取一帧；返回 NULL = 读端已 EOF 且队列空（或收到退出请求）
static char* inbox_pop(void) {
    char* out = NULL;
    platform_mutex_lock(&s_inbox_mu);
    while (s_inbox_count == 0 && !s_reader_eof && running) {
        // 200ms 一醒：让 Ctrl+C / shutdown 这类"外部让 running=0"能被看到
        platform_cond_timedwait(&s_inbox_cv, &s_inbox_mu, 200);
    }
    if (s_inbox_count > 0) {
        out = s_inbox[s_inbox_head];
        s_inbox_head = (s_inbox_head + 1) % LSP_INBOX_MAX;
        s_inbox_count--;
    }
    platform_mutex_unlock(&s_inbox_mu);
    if (out) platform_cond_broadcast(&s_inbox_cv);   // 唤醒可能卡在"队列满"的读线程
    return out;
}

// 启动读线程；失败（极少见）⇒ 调用方回退到同步读，行为与旧版一致
static void lsp_reader_start(void) {
    platform_mutex_init(&s_inbox_mu);
    platform_cond_init(&s_inbox_cv);
    PlatformThread th;
    if (platform_thread_create(&th, lsp_reader_main, NULL) == 0) {
        s_reader_started = 1;
    }
}

// ==================== 请求取消（★ 2026-12-07）====================
// 专业 LSP 在"请求排队"时用的不是"多开线程硬算"，而是**丢弃过期请求**（clangd / rust-analyzer
// 都靠这个；协议里的 `$/cancelRequest` / 结果错误码 -32800 RequestCancelled 就是配套语义）。
// 这里做的是"不用客户端开口的取消"：队列里已经躺着**同一种**只读请求（补全/悬停/跳转/引用…）
// 的更新版本 ⇒ 刚取出来的这条必然已经过期，直接回 -32800 丢掉，连 33ms 都不必花。
//
// ⚠ 只丢**只读请求**（有 id、幂等）。`didChange` / `didOpen` / `didClose` 这类**通知绝不丢** ——
//   它们是状态更新，丢了就是丢用户编辑（LSP 也要求按序应用）。所以"并行"的收益放在请求侧，
//   状态侧保持严格串行。
static int s_cancelled_total = 0;

// 从报文里取 "method"（协议里 method 一定在 params 之前，所以第一次出现就是它）
static int msg_method(const char* m, char* out, int cap) {
    if (!m || cap <= 1) return -1;
    const char* p = strstr(m, "\"method\"");
    if (!p) return -1;
    p += 8;
    while (*p && *p != ':') p++;
    if (!*p) return -1;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '"') return -1;
    p++;
    int i = 0;
    while (*p && *p != '"' && i < cap - 1) out[i++] = *p++;
    out[i] = '\0';
    return 0;
}

// 从报文里取 "id"（数字）；没有 id（= 通知）返回 -1
static int msg_id(const char* m) {
    if (!m) return -1;
    const char* p = strstr(m, "\"id\"");
    if (!p) return -1;
    p += 4;
    while (*p && *p != ':') p++;
    if (!*p) return -1;
    p++;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '-' && (*p < '0' || *p > '9')) return -1;
    return atoi(p);
}

// 这些方法都是"只读、幂等"，被更新版本覆盖后可以安全丢弃
static int method_is_cancelable(const char* meth) {
    static const char* names[] = {
        "textDocument/completion", "textDocument/hover", "textDocument/definition",
        "textDocument/references", "textDocument/signatureHelp", "textDocument/documentSymbol",
        "textDocument/foldingRange", "textDocument/codeAction", "textDocument/diagnostic",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (strcmp(meth, names[i]) == 0) return 1;
    }
    return 0;
}

// 队列里是否还有**同一个方法的请求**（说明手上这条已被覆盖）
static int inbox_has_newer_locked(const char* meth) {
    for (int i = 0; i < s_inbox_count; i++) {
        char om[64];
        char* m = s_inbox[(s_inbox_head + i) % LSP_INBOX_MAX];
        if (msg_method(m, om, sizeof om) != 0) continue;
        if (strcmp(om, meth) == 0 && msg_id(m) >= 0) return 1;
    }
    return 0;
}

// true = 这条请求已被队列里的更新版本覆盖
static int inbox_superseded(const char* message) {
    char meth[64];
    if (msg_method(message, meth, sizeof meth) != 0) return 0;
    if (!method_is_cancelable(meth)) return 0;
    if (msg_id(message) < 0) return 0;
    platform_mutex_lock(&s_inbox_mu);
    int dup = inbox_has_newer_locked(meth);
    platform_mutex_unlock(&s_inbox_mu);
    return dup;
}

// 信号处理
static void signal_handler(int sig) {
    (void)sig;  // 抑制未使用参数警告
    running = 0;
}

// 创建服务器
LspServer* lsp_server_create(void) {
    LspServer* server = (LspServer*)calloc(1, sizeof(LspServer));
    if (!server) return NULL;
    
    server->state = LSP_STATE_UNINITIALIZED;
    server->log_level = LSP_LOG_INFO;
    server->completion_provider = true;
    server->hover_provider = true;
    server->definition_provider = true;
    server->diagnostic_provider = true;
    server->document_symbol_provider = true;
    
    // 日志文件已禁用
    server->log_file = NULL;
    
    fprintf(stderr, "[LSP] Leno Lsp Server v%s starting... [MODULAR-COMPLETE-CTX v2]\n", LSP_VERSION);
    fflush(stderr);

    // 初始化 GC（实例方法注册需要）
    gc_init();
    lsp_log(server, LSP_LOG_INFO, "GC initialized");

    // S10（2026-10-01 收官）：7 类文本扫描链**已整体退役**，模块符号表只能由
    // 「parser AST 填充器」产出。这两个注册此前只在 `src/main.c`（CLI 入口）里调过一次
    // ⇒ LSP 作为**另一个宿主**从来没注册：`g_ast_fill_provider` 恒为 NULL、
    // `module_set_export_names_provider` 也是空的 ⇒ 所有模块符号表都是**空表**，症状：
    //   ① 悬停 `SDL3.createTitleBar` 查不到模块函数 ⇒ 只有个符号名、没有任何参数/返回类型；
    //   ② 语义分析把每个跨模块引用都判成未定义 ⇒ 一个文件几百条误报（"还有很多误报"）。
    // ⚠ 必须在**任何模块加载/编译之前**注册（同 main.c 的顺序与理由）。
    module_ast_exports_register();
    module_ast_symbols_register();
    lsp_log(server, LSP_LOG_INFO, "AST export/symbol providers registered");

    // ★ 2026-12-09：原生模块的方法元数据也必须在 LSP 里注册。
    //   此前 LSP 只注册了实例方法，`native_get_module_method_arity("rands","array")`
    //   永远返回 -1 ⇒ `import rands as rand; rand.array(1,` 的签名提示为空（用户实测）。
    //   CLI 入口 main.c 会调 native_init_all_modules()，LSP 是另一个宿主，必须自己调一次。
    native_init_all_modules();
    lsp_log(server, LSP_LOG_INFO, "Native modules initialized");

    // 初始化实例方法元数据（只需初始化一次）
    native_register_all_instance_method_metas();
    lsp_log(server, LSP_LOG_INFO, "Instance method metas initialized");

    return server;
}

// 销毁服务器
void lsp_server_destroy(LspServer* server) {
    if (!server) return;
    
    lsp_log(server, LSP_LOG_INFO, "Server shutting down...");
    
    // 关闭所有文档
    LspTextDocument* doc = server->documents;
    while (doc) {
        LspTextDocument* next = doc->next;
        free(doc->uri);
        free(doc->content);
        free(doc);
        doc = next;
    }
    
    free(server->root_path);
    
    // 释放 GC 管理的所有对象（之前未调用，导致内存泄露）
    gc_free_all();
    
    free(server);
}

// 日志记录 - 输出到 stderr
void lsp_log(LspServer* server, LspLogLevel level, const char* fmt, ...) {
    if (!server || level > server->log_level) return;
    
    const char* level_str[] = {"ERROR", "WARN", "INFO", "DEBUG"};
    
    fprintf(stderr, "[%s] ", level_str[level]);
    
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    
    fprintf(stderr, "\n");
}

// 运行服务器主循环
int lsp_server_run(LspServer* server) {
    if (!server) return 1;
    
    // 设置信号处理
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);
    
    #ifndef _WIN32
    signal(SIGPIPE, SIG_IGN); // 忽略管道破裂信号
    #endif
    
    // 设置 stdin/stdout 为二进制模式（Windows）
    #ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
    #endif
    
    lsp_log(server, LSP_LOG_INFO, "Server ready, waiting for connections...");
    fprintf(stderr, "[LSP] Server started, waiting for messages...\n");
    fflush(stderr);

    // ★ 2026-12-07：读线程先起来 —— 之后主线程 analyze 再慢，stdin 也一直被排空
    lsp_reader_start();
    fprintf(stderr, "[LSP] stdin reader %s\n", s_reader_started ? "started (thread)" : "unavailable, fallback sync");
    fflush(stderr);
    
    // 主消息循环
    while (running && server->state != LSP_STATE_SHUTDOWN) {
        fprintf(stderr, "[LSP] Waiting for message...\n");
        fflush(stderr);
        
        char* message = s_reader_started ? inbox_pop() : lsp_read_message(stdin);
        
        if (!message) {
            fprintf(stderr, "[LSP] lsp_read_message returned NULL\n");
            fflush(stderr);
            int at_eof = s_reader_started ? s_reader_eof : feof(stdin);
            if (at_eof) {
                lsp_log(server, LSP_LOG_INFO, "EOF received, exiting...");
                fprintf(stderr, "[LSP] EOF received, exiting...\n");
                break;
            }
            if (!running) break;            // 收到的退出信号（Ctrl+C 等）
            continue;
        }

        // ★ 2026-12-07：过期请求直接取消（见"请求取消"的说明）。通知类（didChange 等）永不丢。
        while (message && inbox_superseded(message)) {
            int cid = msg_id(message);
            s_cancelled_total++;
            fprintf(stderr, "[LSP] 丢弃过期请求 id=%d（队列里已有更新版本，累计 %d）\n",
                    cid, s_cancelled_total);
            fflush(stderr);
            if (cid >= 0) {
                char* cancel = lsp_create_error(cid, -32800, "Request cancelled");
                if (cancel) { lsp_write_message(stdout, cancel); free(cancel); }
            }
            free(message);
            message = s_reader_started ? inbox_pop() : lsp_read_message(stdin);
            if (!message) break;
        }
        if (!message) {
            int at_eof2 = s_reader_started ? s_reader_eof : feof(stdin);
            if (at_eof2 || !running) break;
            continue;
        }
        
        fprintf(stderr, "[LSP] Received message: %.100s...\n", message);
        fflush(stderr);
        
        lsp_log(server, LSP_LOG_DEBUG, "Received: %s", message);
        
        char* response = lsp_handle_message(server, message);
        free(message);
        
        if (response) {
            fprintf(stderr, "[LSP] Sending response: %.100s...\n", response);
            fflush(stderr);
            lsp_log(server, LSP_LOG_DEBUG, "Sending: %s", response);
            lsp_write_message(stdout, response);
            free(response);
        } else if (server->state == LSP_STATE_SHUTDOWN) {
            // exit 通知
            fprintf(stderr, "[LSP] Shutdown requested\n");
            break;
        }
    }

    // 通知读线程退出（它可能正卡在 fgets 上 —— 进程紧接着就结束，不 join，避免等 stdin）
    platform_mutex_lock(&s_inbox_mu);
    s_reader_stop = 1;
    platform_mutex_unlock(&s_inbox_mu);
    platform_cond_broadcast(&s_inbox_cv);

    return 0;
}

// 停止服务器
void lsp_server_stop(LspServer* server) {
    (void)server;  // 抑制未使用参数警告
    running = 0;
}

// 主函数
int main(int argc, char* argv[]) {
    // 检查命令行参数
    bool stdio_mode = true;
    int port = 0;
    
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            port = atoi(argv[i + 1]);
            stdio_mode = false;
            i++;
        }
        else if (strcmp(argv[i], "--help") == 0) {
            printf("Leno Language Server Protocol (LSP) Implementation\n");
            printf("Usage: %s [options]\n", argv[0]);
            printf("Options:\n");
            printf("  --port <port>  Listen on TCP port instead of stdin/stdout\n");
            printf("  --help         Show this help message\n");
            printf("  --version      Show version information\n");
            return 0;
        }
        else if (strcmp(argv[i], "--version") == 0) {
            printf("Leno LSP Server v%s (Protocol v%s)\n", 
                   LSP_VERSION, LSP_PROTOCOL_VERSION);
            return 0;
        }
    }
    
    // 创建服务器
    LspServer* server = lsp_server_create();
    if (!server) {
        fprintf(stderr, "Failed to create server\n");
        return 1;
    }
    
    int result = 0;
    
    if (stdio_mode) {
        // 标准输入输出模式（VS Code 默认）
        result = lsp_server_run(server);
    } else {
        // TCP 模式（可选）
        fprintf(stderr, "TCP mode not yet implemented (port: %d)\n", port);
        result = 1;
    }
    
    lsp_server_destroy(server);
    return result;
}
