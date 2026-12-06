#include "include/lenolang.h"
#include "include/native.h"
#include "include/platform.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>      // ★ 2026-11-09：files.size() 的 stat() 分支（Windows 也提供）

// ==================== 文件对象操作 ====================

// 创建文件对象
static ObjFile* file_new(FILE* fp, ObjString* path, ObjString* mode) {
    ObjFile* file = (ObjFile*)gc_alloc(sizeof(ObjFile), OBJ_FILE);
    if (!file) return NULL;

    file->fp = fp;
    file->path = path;
    gc_write_barrier((Object*)file, val_obj((Object*)path));
    file->mode = mode;
    gc_write_barrier((Object*)file, val_obj((Object*)mode));
    file->is_closed = 0;
    return file;
}

// ==================== 静态辅助函数 ====================

// 检查值是否是文件对象
static int is_file_value(Value value) {
    return val_is_obj(value) && val_as_obj(value)->type == OBJ_FILE;
}

static int is_string_value(Value value) {
    return val_is_obj(value) && val_as_obj(value)->type == OBJ_STRING;
}

static ObjString* value_to_objstring(Value value) {
    if (is_string_value(value)) {
        return (ObjString*)val_as_obj(value);
    }
    char* temp = value_to_string(value);
    ObjString* result = str_copy(temp, (int)strlen(temp));
    free(temp);
    return result;
}

// ==================== 文件方法 ====================

// f.read() 或 f.read(n)
static Value file_method_read(int argCount, Value* args) {
    (void)argCount;
    if (!is_file_value(args[0])) {
        native_throw_error("read 方法需要文件对象作为 receiver");
        return val_null();
    }

    ObjFile* file = (ObjFile*)val_as_obj(args[0]);
    if (file->is_closed || !file->fp) {
        native_throw_error("无法读取行");
        return val_null();
    }

    // 检查模式是否允许读取
    //   ★ 2026-12-05（压测）：追加模式（"a"/"ab"）同样是**只写**流 —— 原来只查 'w'，
    //     `files.open(p,"a").read()` 走 fread 返回 0 ⇒ 静默给空串（看着像"空文件"）✗
    const char* md = file->mode->chars;
    if ((strchr(md, 'w') || strchr(md, 'a')) && !strchr(md, '+')) {
        native_throw_error("文件以写入模式打开，无法读取");
        return val_null();
    }

    if (argCount == 1) {
        // 读取全部内容
        // ★ 同 native_files_read：不靠 fseek/ftell 的「文件大小」——/proc、/sys 这类伪文件
        //   上报 size=0，原实现直接返回空串 ✗ 改为从当前位置边读边扩容到 EOF ✓
        size_t cap = 4096, read_size = 0;
        char* buffer = (char*)malloc(cap + 1);
        if (!buffer) {
            native_throw_error("内存分配失败");
            return val_null();
        }
        for (;;) {
            if (read_size == cap) {
                cap *= 2;
                char* nb = (char*)realloc(buffer, cap + 1);
                if (!nb) { free(buffer); native_throw_error("内存分配失败"); return val_null(); }
                buffer = nb;
            }
            size_t n = fread(buffer + read_size, 1, cap - read_size, file->fp);
            read_size += n;
            if (n == 0) break;      // EOF（或读错误）
        }
        buffer[read_size] = '\0';

        ObjString* result = str_copy(buffer, (int)read_size);
        free(buffer);
        return val_obj((Object*)result);
    } else {
        // 读取指定字节数
        if (!val_is_num(args[1])) {
            native_throw_error("读取字节数必须是数字");
            return val_null();
        }
        // ⚠ 不能 `(int)value_to_double(...)`：2^32+k 会被截成 k（静默少读），
        //   或截成负数后误报"必须大于0"（2026-11-30 修）。
        int64_t n64 = val_is_bigint(args[1])
            ? bigint_to_int64(val_as_bigint(args[1]))
            : (int64_t)val_as_num(args[1]);
        if (n64 <= 0) {
            native_throw_error("读取字节数必须大于0");
            return val_null();
        }
        if (n64 > 2147483647LL) {
            native_throw_error("读取字节数过大（单次上限 2^31-1）");
            return val_null();
        }
        int n = (int)n64;

        char* buffer = (char*)malloc(n + 1);
        if (!buffer) {
            native_throw_error("内存分配失败");
            return val_null();
        }

        size_t read_size = fread(buffer, 1, n, file->fp);
        buffer[read_size] = '\0';

        /* 确保 UTF-8 字符边界完整：若尾部截断了多字节序列，回退到上一个完整字符 */
        /* 注意：二进制模式（含'b'）时不做 UTF-8 处理，直接按原始字节读写 */
        if (read_size > 0 && !strchr(file->mode->chars, 'b')) {
            size_t safe_len = read_size;
            unsigned char last = (unsigned char)buffer[safe_len - 1];
            /* 尾字节(0x80-0xBF)说明多字节序列被截断，向前找到首字节 */
            if (last >= 0x80 && last <= 0xBF) {
                while (safe_len > 0 && (unsigned char)buffer[safe_len - 1] >= 0x80
                       && (unsigned char)buffer[safe_len - 1] <= 0xBF) {
                    safe_len--;
                }
                /* 首字节也去掉，这样剩余部分全是完整字符 */
                if (safe_len > 0 && (unsigned char)buffer[safe_len - 1] >= 0xC0) {
                    safe_len--;
                }
            }
            /* 回退多读的字节：让文件指针退到完整字符边界 */
            long rollback = (long)(read_size - safe_len);
            if (rollback > 0) fseek(file->fp, -rollback, SEEK_CUR);
            buffer[safe_len] = '\0';
            read_size = safe_len;
        }

        ObjString* result = str_copy(buffer, (int)read_size);
        free(buffer);
        return val_obj((Object*)result);
    }
}

// f.readline()
static Value file_method_readline(int argCount, Value* args) {
    (void)argCount;
    if (!is_file_value(args[0])) {
        native_throw_error("readline 方法需要文件对象作为 receiver");
        return val_null();
    }

    ObjFile* file = (ObjFile*)val_as_obj(args[0]);
    if (file->is_closed || !file->fp) {
        native_throw_error("无法读取已关闭的文件");
        return val_null();
    }

    // 动态缓冲区读取一行
    int capacity = 256;
    int count = 0;
    char* buffer = (char*)malloc(capacity);
    if (!buffer) {
        native_throw_error("内存分配失败");
        return val_null();
    }

    int c;
    while ((c = fgetc(file->fp)) != EOF && c != '\n') {
        if (count + 1 >= capacity) {
            capacity *= 2;
            char* new_buffer = (char*)realloc(buffer, capacity);
            if (!new_buffer) {
                free(buffer);
                native_throw_error("内存分配失败");
                return val_null();
            }
            buffer = new_buffer;
        }
        buffer[count++] = (char)c;
    }

    buffer[count] = '\0';
    // ★ 2026-12-05（压测）：CRLF 文件的 `\r` 也属于换行 —— 与 readlines 同口径剥掉。
    //   原来 readline 只去掉 '\n' ⇒ 同一份 CRLF 文件 `readline()` 得 "a\r"、
    //   `readlines()` 得 "a"（两条路口径打架，静默多出一个字符）。
    if (count > 0 && buffer[count - 1] == '\r') count--;
    ObjString* result = str_copy(buffer, count);
    free(buffer);
    return val_obj((Object*)result);
}

// f.readlines()
static Value file_method_readlines(int argCount, Value* args) {
    (void)argCount;
    if (!is_file_value(args[0])) {
        native_throw_error("readlines 方法需要文件对象作为 receiver");
        return val_null();
    }

    ObjFile* file = (ObjFile*)val_as_obj(args[0]);
    if (file->is_closed || !file->fp) {
        native_throw_error("无法读取已关闭的文件");
        return val_null();
    }

    // 先回到文件开头
    fseek(file->fp, 0, SEEK_SET);

    ObjArray* lines = arr_new(16);
    // ★ 2026-12-05（压测）：改成**可增长**的行缓冲（fgetc 逐字符）。
    //   原实现用 `char buffer[4096]` + fgets ⇒ 一行超过 4095 字符时会被**切成多段**，
    //   每段都当成"一行"塞进数组（实测 5000 字符的行 ⇒ readlines 给 3 个元素：
    //   4095 + 905 + short，调用方按行处理就静默错乱 ✗）。压缩后的 JSON / JS 正是这种长行。
    //   顺带：逐字符读也顺带正确处理了内容里的 NUL（fgets + strlen 会在 NUL 处截断）。
    int cap = 256;
    int count = 0;
    char* buffer = (char*)malloc((size_t)cap);
    if (!buffer) {
        native_throw_error("内存分配失败");
        return val_null();
    }

    for (;;) {
        int c = fgetc(file->fp);
        if (c == EOF) {
            // 最后一行（没有以 '\n' 结尾）；空文件 / 文件以 '\n' 结尾时 count == 0 ⇒ 不补空行
            if (count > 0) {
                int len = count;
                if (len > 0 && buffer[len - 1] == '\r') len--;
                if (lines->count >= lines->capacity) arr_grow(lines);
                lines->elements[lines->count++] = val_obj((Object*)str_copy(buffer, len));
                gc_write_barrier((Object*)lines, lines->elements[lines->count - 1]);
            }
            break;
        }
        if (c == '\n') {
            int len = count;
            if (len > 0 && buffer[len - 1] == '\r') len--;   // CRLF ⇒ 剥掉 '\r'
            if (lines->count >= lines->capacity) arr_grow(lines);
            lines->elements[lines->count++] = val_obj((Object*)str_copy(buffer, len));
            gc_write_barrier((Object*)lines, lines->elements[lines->count - 1]);
            count = 0;
            continue;
        }
        if (count + 1 >= cap) {
            cap *= 2;
            char* nb = (char*)realloc(buffer, (size_t)cap);
            if (!nb) {
                free(buffer);
                native_throw_error("内存分配失败");
                return val_null();
            }
            buffer = nb;
        }
        buffer[count++] = (char)c;
    }

    free(buffer);
    return val_obj((Object*)lines);
}

// f.write(string)
static Value file_method_write(int argCount, Value* args) {
    (void)argCount;
    if (!is_file_value(args[0])) {
        native_throw_error("write 方法需要文件对象作为 receiver");
        return val_null();
    }

    ObjFile* file = (ObjFile*)val_as_obj(args[0]);
    if (file->is_closed || !file->fp) {
        native_throw_error("无法写入已关闭的文件");
        return val_null();
    }

    // 获取要写入的字符串
    ObjString* str = value_to_objstring(args[1]);

    size_t written = fwrite(str->chars, 1, str->len, file->fp);
    // ★ 2026-11-15：**写不全就报错**。原来直接把"写进去几个字节"当返回值 ⇒ 用只读模式
    //   打开的文件调用 write 会静默得到 0（看着像"写了 0 字节"，实际是**一个字节都没写** ✗）；
    //   磁盘满 / 句柄异常同理。返回值只该表示"成功写了多少"，失败得响亮 ✓
    if (written != (size_t)str->len) {
        char msg[192];
        snprintf(msg, sizeof(msg),
                 "写入失败：只写入 %zu/%d 字节（文件可能是以只读模式打开的，或磁盘已满）",
                 written, str->len);
        native_throw_error(msg);
        return val_null();
    }
    return val_int((int)written);
}

// f.writeln(string)
static Value file_method_writeln(int argCount, Value* args) {
    (void)argCount;
    if (!is_file_value(args[0])) {
        native_throw_error("writeln 方法需要文件对象作为 receiver");
        return val_null();
    }

    ObjFile* file = (ObjFile*)val_as_obj(args[0]);
    if (file->is_closed || !file->fp) {
        native_throw_error("无法写入已关闭的文件");
        return val_null();
    }

    // 获取要写入的字符串
    ObjString* str = value_to_objstring(args[1]);

    size_t w1 = fwrite(str->chars, 1, str->len, file->fp);
    size_t w2 = fwrite("\n", 1, 1, file->fp);
    // ★ 2026-11-15：与 write 同口径 —— 写失败必须报错（原来完全忽略返回值 ✗）
    if (w1 != (size_t)str->len || w2 != 1) {
        native_throw_error("writeln 写入失败（文件可能是以只读模式打开的，或磁盘已满）");
        return val_null();
    }

    return val_null();
}

// f.seek(pos, whence="set")
static Value file_method_seek(int argCount, Value* args) {
    (void)argCount;
    if (!is_file_value(args[0])) {
        native_throw_error("seek 方法需要文件对象作为 receiver");
        return val_null();
    }

    ObjFile* file = (ObjFile*)val_as_obj(args[0]);
    if (file->is_closed || !file->fp) {
        native_throw_error("无法定位已关闭的文件");
        return val_null();
    }

    if (!val_is_num(args[1])) {
        native_throw_error("seek 位置必须是数字");
        return val_null();
    }
    // ⚠ 不能 `(int)value_to_double(...)`：那是 **32 位**截断 ⇒
    //   `f.seek(3000000000)` 变成 -1294967296（fseek 失败返回 -1，写回位置 0），
    //   `f.seek(4294967296)` 变成 0（静默不动）—— 大文件/稀疏文件定位全错（2026-11-30 修）。
    //   同时 tell() 对 >2^47 会返回 bigint，所以这里要按 bigint 取 int64。
    int64_t pos = val_is_bigint(args[1])
        ? bigint_to_int64(val_as_bigint(args[1]))
        : (int64_t)val_as_num(args[1]);
    int whence = SEEK_SET;  // 默认从头开始

    if (argCount >= 3) {
        // ★ 2026-12-05（压测）：未知的 whence **必须报错** —— 原来只认 set/cur/end，
        //   其余（`"END"` 大小写写错、`"bogus"`）静默按 "set" 处理 ⇒
        //   `f.seek(2,"END")` 变成"从头数 2 字节"（返回 0、tell 却是 2），定位静默错位 ✗
        if (!is_string_value(args[2])) {
            native_throw_error("seek 的 whence 必须是字符串（\"set\" / \"cur\" / \"end\"）");
            return val_null();
        }
        ObjString* whence_str = (ObjString*)val_as_obj(args[2]);
        if (strcmp(whence_str->chars, "set") == 0) {
            whence = SEEK_SET;
        } else if (strcmp(whence_str->chars, "cur") == 0) {
            whence = SEEK_CUR;
        } else if (strcmp(whence_str->chars, "end") == 0) {
            whence = SEEK_END;
        } else {
            char msg[192];
            snprintf(msg, sizeof(msg),
                     "seek: 无法识别的 whence '%s'（只支持 \"set\" / \"cur\" / \"end\"，区分大小写）",
                     whence_str->chars);
            native_throw_error(msg);
            return val_null();
        }
    }

    int result = 0;
#ifdef _WIN32
    result = _fseeki64(file->fp, (__int64)pos, whence);
#else
    result = fseek(file->fp, (long)pos, whence);   // LP64 下 long 是 64 位
#endif
    return val_int(result);
}

// f.tell()
static Value file_method_tell(int argCount, Value* args) {
    (void)argCount;
    if (!is_file_value(args[0])) {
        native_throw_error("tell 方法需要文件对象作为 receiver");
        return val_null();
    }

    ObjFile* file = (ObjFile*)val_as_obj(args[0]);
    if (file->is_closed || !file->fp) {
        native_throw_error("无法获取已关闭文件的位置");
        return val_null();
    }

#ifdef _WIN32
    // ★ 2026-11-30：Windows 的 `ftell` 是 **32 位** `long` —— 位置 >2GB 时直接返回 -1
    //   （实测：`seek(3e9)` 返回 0 成功、紧接着 `tell()` 却是 -1、`len()` 变 0，
    //   因为 `len` 里同样用 `ftell` 取当前值/文件尾）。必须走 `_ftelli64`。
    long long pos = _ftelli64(file->fp);
#else
    long long pos = (long long)ftell(file->fp);
#endif
    // ⚠ `long` 在 LP64（Linux/macOS）是 64 位 ⇒ `val_int((int)pos)` 会截断（2026-10-12 修）。
    //   ★ 2026-11-30：并非"文件偏移到不了 int48" —— xfs/btrfs 单文件可达 8EiB，
    //     稀疏文件的偏移/大小可以 >2^47（128TiB）⇒ 必须走 val_int_safe 升 bigint，
    //     否则 `val_int` 按低 48 位掩码静默截断（ext4 上限 16TiB 掩盖了这个问题）。
    return val_int_safe((int64_t)pos);
}

// f.len()
static Value file_method_len(int argCount, Value* args) {
    (void)argCount;
    if (!is_file_value(args[0])) {
        native_throw_error("len 方法需要文件对象作为 receiver");
        return val_null();
    }

    ObjFile* file = (ObjFile*)val_as_obj(args[0]);
    if (file->is_closed || !file->fp) {
        native_throw_error("无法获取已关闭文件的大小");
        return val_null();
    }

#ifdef _WIN32
    // ★ 2026-11-30：同 tell —— `ftell` 在 Windows 是 32 位 long，>2GB 时返回 -1；
    //   这里既用它取"当前位置"（用于回填），也用它取"文件尾"（len 的返回值），
    //   两处都必须换成 `_ftelli64` / `_fseeki64`，否则 3GB 稀疏文件 len() 报 0。
    long long current = _ftelli64(file->fp);
    _fseeki64(file->fp, 0, SEEK_END);
    long long size = _ftelli64(file->fp);
    _fseeki64(file->fp, current, SEEK_SET);
#else
    long long current = (long long)ftell(file->fp);
    fseek(file->fp, 0, SEEK_END);
    long long size = (long long)ftell(file->fp);
    fseek(file->fp, (long)current, SEEK_SET);
#endif

    // 同上：`long` 在 LP64 是 64 位 ⇒ 走 val_int_safe（>2^47 的文件在 xfs/btrfs 可达）
    return val_int_safe((int64_t)size);
}

// f.eof()
static Value file_method_eof(int argCount, Value* args) {
    (void)argCount;
    if (!is_file_value(args[0])) {
        native_throw_error("eof 方法需要文件对象作为 receiver");
        return val_null();
    }

    ObjFile* file = (ObjFile*)val_as_obj(args[0]);
    if (file->is_closed || !file->fp) {
        return val_bool(1);
    }

    return val_bool(feof(file->fp) != 0);
}

// f.close()
static Value file_method_close(int argCount, Value* args) {
    (void)argCount;
    if (!is_file_value(args[0])) {
        native_throw_error("close 方法需要文件对象作为 receiver");
        return val_null();
    }

    ObjFile* file = (ObjFile*)val_as_obj(args[0]);
    if (!file->is_closed && file->fp) {
        fclose(file->fp);
        file->fp = NULL;
        file->is_closed = 1;
    }

    return val_null();
}

// ==================== 模块静态方法 ====================

// files.open(path, mode)
static Value native_files_open(int argCount, Value* args) {
    (void)argCount;   // 个数由编译期把关（2026-10-01 实测：「参数数量不匹配」）⇒ 运行期不重复检查

    if (!is_string_value(args[0]) || !is_string_value(args[1])) {
        native_throw_error("open 参数必须是字符串");
        return val_null();
    }

    ObjString* path = (ObjString*)val_as_obj(args[0]);
    ObjString* mode = (ObjString*)val_as_obj(args[1]);

#ifdef _WIN32
    /* Windows: 使用 _wfopen 支持中文路径 */
    wchar_t* wpath = utf8_to_utf16(path->chars);
    wchar_t* wmode = utf8_to_utf16(mode->chars);
    FILE* fp = NULL;
    if (wpath && wmode) {
        fp = _wfopen(wpath, wmode);
    }
    free(wpath);
    free(wmode);
#else
    FILE* fp = fopen(path->chars, mode->chars);
#endif
    if (!fp) {
        char msg[128];
        snprintf(msg, sizeof(msg), "无法打开文件 '%s'", path->chars);
        native_throw_error(msg);
        return val_null();
    }

    ObjFile* file = file_new(fp, path, mode);
    return val_obj((Object*)file);
}

// files.exists(path)
static Value native_files_exists(int argCount, Value* args) {
    (void)argCount;   // 个数由编译期把关（2026-10-01 实测：「参数数量不匹配」）⇒ 运行期不重复检查

    if (!is_string_value(args[0])) {
        native_throw_error("exists 参数必须是字符串");
        return val_null();
    }

    ObjString* path = (ObjString*)val_as_obj(args[0]);
    // ★ 2026-11-11：改成**真正的"路径是否存在"**（与 dirs.exists 同一口径）。
    //   旧实现是 `fopen(path, "r")` —— 那是"能不能以读方式打开"，于是：
    //     · **目录** ⇒ Windows 上 _wfopen 失败 ⇒ 返回 false ✗（实测：mkdir_p 建好的目录，
    //       `files.exists(dir)` 是 false，而 `dirs.exists(dir)` 是 true —— 同名函数两种口径 ✗）
    //     · 无读权限的文件 ⇒ 同样 false（文件明明在）
    //   现在用"取属性"判存在（目录、文件都算存在），语义就是函数名说的那个意思。
#ifdef _WIN32
    wchar_t* wpath = utf8_to_utf16(path->chars);
    if (!wpath) return val_bool(0);
    DWORD attr = GetFileAttributesW(wpath);
    free(wpath);
    return val_bool(attr != INVALID_FILE_ATTRIBUTES);
#else
    struct stat st;
    return val_bool(stat(path->chars, &st) == 0);
#endif
}

// files.size(path) -> int
//   ★ 2026-11-09 新增：只**取大小**，不读内容。
//   为什么必须有：在这之前想知道一个文件多大，唯一办法是 `files.read(path).byte_len()`
//   —— 那是**把整个文件读进内存**。实测（AriaDeployd）：分块上传每块写完都要校验落盘大小，
//   于是 4.4MB 的 exe 分 3 块就要多读 4.4MB，纯浪费；而且分块越多浪费越线性增长。
//   语义：文件不存在 / 无权限 ⇒ **抛错**（不返回 -1，避免和"空文件 0 字节"混淆）。
static Value native_files_size(int argCount, Value* args) {
    (void)argCount;

    if (!is_string_value(args[0])) {
        native_throw_error("size 参数必须是字符串");
        return val_null();
    }

    ObjString* path = (ObjString*)val_as_obj(args[0]);
#ifdef _WIN32
    wchar_t* wpath = utf8_to_utf16(path->chars);
    if (!wpath) {
        native_throw_error("size: 路径编码转换失败");
        return val_null();
    }
    WIN32_FILE_ATTRIBUTE_DATA fa;
    BOOL ok = GetFileAttributesExW(wpath, GetFileExInfoStandard, &fa);
    free(wpath);
    if (!ok) {
        native_throw_error("size: 文件不存在或无法访问");
        return val_null();
    }
    // nFileSizeHigh/Low 拼成 64 位（>4GB 也正确；>2^47 走 bigint）
    int64_t sz = ((int64_t)fa.nFileSizeHigh << 32) | (int64_t)fa.nFileSizeLow;
    return val_int_safe(sz);
#else
    struct stat st;
    if (stat(path->chars, &st) != 0) {
        native_throw_error("size: 文件不存在或无法访问");
        return val_null();
    }
    return val_int_safe((int64_t)st.st_size);
#endif
}

// files.delete(path)
static Value native_files_delete(int argCount, Value* args) {
    (void)argCount;   // 个数由编译期把关（2026-10-01 实测：「参数数量不匹配」）⇒ 运行期不重复检查

    if (!is_string_value(args[0])) {
        native_throw_error("delete 参数必须是字符串");
        return val_null();
    }

    ObjString* path = (ObjString*)val_as_obj(args[0]);
#ifdef _WIN32
    wchar_t* wpath = utf8_to_utf16(path->chars);
    int result = -1;
    if (wpath) {
        result = _wremove(wpath);
    }
    free(wpath);
#else
    int result = remove(path->chars);
#endif
    return val_bool(result == 0);
}

// files.copy(src, dst) -> bool（2026-12-06）
//   框架此前只有 delete/rename，没有"复制文件" ⇒ 资源管理器的「复制 / 剪切 + 粘贴」没法做，
//   应用侧要么 shell 调用、要么手写二进制拷贝 —— 补在这里。
//   ⚠ 语义：**目标已存在就覆盖**（调用方如 IDE 粘贴前自行决定是否提示）；目录不支持（只拷文件）。
static Value native_files_copy(int argCount, Value* args) {
    (void)argCount;   // 个数由编译期把关，运行期不重复检查
    if (!is_string_value(args[0]) || !is_string_value(args[1])) {
        native_throw_error("copy 的 src / dst 必须是字符串");
        return val_null();
    }
    ObjString* src = (ObjString*)val_as_obj(args[0]);
    ObjString* dst = (ObjString*)val_as_obj(args[1]);
#ifdef _WIN32
    wchar_t* ws = utf8_to_utf16(src->chars);
    wchar_t* wd = utf8_to_utf16(dst->chars);
    BOOL ok = FALSE;
    if (ws && wd) ok = CopyFileW(ws, wd, FALSE);   // FALSE = 允许覆盖
    free(ws); free(wd);
    return val_bool(ok == TRUE);
#else
    FILE* in = fopen(src->chars, "rb");
    if (!in) { return val_bool(0); }
    FILE* out = fopen(dst->chars, "wb");
    if (!out) { fclose(in); return val_bool(0); }
    char buf[65536];
    size_t got = 0;
    int ok = 1;
    while ((got = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, got, out) != got) { ok = 0; break; }
    }
    if (ferror(in)) { ok = 0; }
    fclose(in);
    fclose(out);
    if (!ok) { remove(dst->chars); }
    return val_bool(ok);
#endif
}

// files.read(path) - 快捷读取全部
static Value native_files_read(int argCount, Value* args) {
    (void)argCount;   // 个数由编译期把关（2026-10-01 实测：「参数数量不匹配」）⇒ 运行期不重复检查

    if (!is_string_value(args[0])) {
        native_throw_error("read 参数必须是字符串");
        return val_null();
    }

    ObjString* path = (ObjString*)val_as_obj(args[0]);
#ifdef _WIN32
    wchar_t* wpath = utf8_to_utf16(path->chars);
    FILE* fp = NULL;
    if (wpath) {
        // ★ 二进制打开（2026-10-02 修）：文本模式的 `"r"` 会**静默做行尾翻译**（CRLF → LF）
        //   —— 与本函数的契约不符（它只承诺"剥 BOM"，从没承诺"归一化换行"）✗
        //   实测：CRLF 文件读出来每行少一个 CR；调用方再写回 ⇒ 整份文件的行尾被改掉。
        //   现在"读进来什么样、字节就是什么样"（BOM 仍按下面的既定规则剥掉 ✓）
        fp = _wfopen(wpath, L"rb");
    }
    free(wpath);
#else
    FILE* fp = fopen(path->chars, "rb");
#endif
    if (!fp) {
        // 消息口径与 native_files_open 逐字一致（带路径）：此前这里只有"无法打开文件"四个字，
        //   调用点 catch 到的 e.msg 看不出是哪个文件 ⇒ 与 open 不一致（2026-09-30 对齐）。
        char msg[128];
        snprintf(msg, sizeof(msg), "无法打开文件 '%s'", path->chars);
        native_throw_error(msg);
        return val_null();
    }

    // ★ 不依赖 fseek/ftell 的「文件大小」：/proc、/sys 这类**伪文件**（以及管道）上报
    //   size=0，按 size 分配会把内容整个漏掉 —— 实测 files.read("/proc/self/stat") 恒为
    //   空串，连带 LenoSys 的 currentPid / listProcesses / processMemoryKb 在 Linux 全废 ✗
    //   改为边读边扩容直到 EOF（对普通文件行为不变 ✓）
    size_t cap = 4096, read_size = 0;
    char* buffer = (char*)malloc(cap + 1);
    if (!buffer) {
        fclose(fp);
        native_throw_error("内存分配失败");
        return val_null();
    }
    for (;;) {
        if (read_size == cap) {
            cap *= 2;
            char* nb = (char*)realloc(buffer, cap + 1);
            if (!nb) { free(buffer); fclose(fp); native_throw_error("内存分配失败"); return val_null(); }
            buffer = nb;
        }
        size_t n = fread(buffer + read_size, 1, cap - read_size, fp);
        read_size += n;
        if (n == 0) break;      // EOF（或读错误）
    }
    buffer[read_size] = '\0';
    fclose(fp);

    // ★ 剥掉 UTF-8 BOM（EF BB BF）——本函数是**文本语义**的快捷读取：
    //   带 BOM 的文件（Windows 记事本、PowerShell 的 `Set-Content -Encoding utf8` 产出）
    //   若原样带出 0xEF 0xBB 0xBF，正则 / 字符串比较 / 数字解析都会**静默失配** ✗
    //   （2026-10-01：examples\工具\lines_check.py 用 `encoding="utf-8-sig"` 正是为躲这个坑）
    //   要原始字节请走 `files.open(p, "rb").read()`（二进制模式**不**做任何处理 ✓）
    size_t skip = 0;
    if (read_size >= 3 && (unsigned char)buffer[0] == 0xEF
        && (unsigned char)buffer[1] == 0xBB && (unsigned char)buffer[2] == 0xBF) {
        skip = 3;
    }

    ObjString* result = str_copy(buffer + skip, (int)(read_size - skip));
    free(buffer);
    return val_obj((Object*)result);
}

// files.write(path, content)
static Value native_files_write(int argCount, Value* args) {
    (void)argCount;   // 个数由编译期把关（2026-10-01 实测：「参数数量不匹配」）⇒ 运行期不重复检查

    if (!is_string_value(args[0])) {
        native_throw_error("write 第一个参数必须是字符串路径");
        return val_null();
    }

    ObjString* path = (ObjString*)val_as_obj(args[0]);
    ObjString* content = value_to_objstring(args[1]);

#ifdef _WIN32
    wchar_t* wpath = utf8_to_utf16(path->chars);
    FILE* fp = NULL;
    if (wpath) {
        // ★ 二进制打开（2026-10-02 修）：文本模式的 `"w"` 会**静默改写字节**（每个 `\n` → `\r\n`）
        //   ⇒ "读进来再写回去"这类最普通的用法会把**每个 LF 文件变成 CRLF**（实测：
        //   `61 0A 62 0A 63 0A`（6 字节）写回变成 `61 0D 0A 62 0D 0A 63 0D 0A`（9 字节））
        //   —— 批量改写工具（examples/工具/leno-replace.leno）第一版就被它坑了 ⇒ 改二进制，
        //   写入即"给什么字节写什么字节" ✓（要 Windows 行尾就自己在内容里写 `\r\n`）
        fp = _wfopen(wpath, L"wb");
    }
    free(wpath);
#else
    FILE* fp = fopen(path->chars, "wb");
#endif
    if (!fp) {
        // 同上：消息带路径，与 open / read 一致（此前只有"无法创建文件"四个字）。
        char msg[128];
        snprintf(msg, sizeof(msg), "无法创建文件 '%s'", path->chars);
        native_throw_error(msg);
        return val_null();
    }

    size_t written = content->len > 0 ? fwrite(content->chars, 1, (size_t)content->len, fp) : 0;
    int close_rc = fclose(fp);
    // ★ 2026-11-15：写不全 / 关闭失败（缓冲刷盘失败，典型是磁盘满）⇒ 报错。
    //   原来完全忽略返回值 ⇒ "写成功"的假象（内容其实没落盘）✗
    if (written != (size_t)content->len || close_rc != 0) {
        char msg[192];
        snprintf(msg, sizeof(msg),
                 "写入文件 '%s' 失败：只写入 %zu/%d 字节（磁盘已满或无权限？）",
                 path->chars, written, content->len);
        native_throw_error(msg);
        return val_null();
    }

    return val_null();
}

// 外部声明：文件方法注册函数
extern void file_register_method(const char* name, ObjNative* method,
                                  TypeKind return_type, TypeKind return_element_type,
                                  NativeParamSpec params);
// 外部声明：创建原生函数对象的辅助函数
extern ObjNative* make_native(NativeFn fn, int arity, const char* name);

// 前向声明：文件实例方法初始化
void files_init_instance_methods(void);

// ==================== 初始化 ====================

void files_init_module(void) {
    // 注册静态方法
    // files.open 返回 TYPE_FILE 类型，让编译器知道变量类型
    TypeKind open_params[] = {TYPE_STRING, TYPE_STRING};
    TypeKind string_params[] = {TYPE_STRING};
    TypeKind string2_params[] = {TYPE_STRING, TYPE_STRING};
    
    native_register_module_method("files", "open", native_files_open, &NATIVE_T_FILE, NATIVE_FIXED(open_params));
    native_register_module_method("files", "exists", native_files_exists, &NATIVE_T_BOOL, NATIVE_FIXED(string_params));
    native_register_module_method("files", "delete", native_files_delete, &NATIVE_T_BOOL, NATIVE_FIXED(string_params));
    // 复制文件（2026-12-06）：src/dst 都必填；目标已存在则覆盖；目录不支持
    native_register_module_method("files", "copy", native_files_copy, &NATIVE_T_BOOL, NATIVE_FIXED(string2_params));
    native_register_module_method("files", "read", native_files_read, &NATIVE_T_STRING, NATIVE_FIXED(string_params));
    // ★ 2026-11-09：只取大小，不读内容。原来量文件大小只能 files.read().byte_len()（整包读进内存），
    //   分块上传逐块校验落盘大小时纯属浪费。不存在/无权限 ⇒ 抛错（区别于"空文件 0 字节"）。
    native_register_module_method("files", "size", native_files_size, &NATIVE_T_INT, NATIVE_FIXED(string_params));
    // 返回 `null`（v3.2.6）：实现是 `return val_null()`（只写盘、不产生值）—— 原来标 any，
    //   连"失败时会 throw"这一条都看不出来；标 null 后 `var x = files.write(...)` 才是诚实推断。
    native_register_module_method("files", "write", native_files_write, &NATIVE_T_NULL, NATIVE_FIXED(string2_params));

    // 调用 files_init_instance_methods 注册文件实例方法
    files_init_instance_methods();
}

// 仅用于编译期注册实例方法元信息（由 native_register_all_instance_method_metas 调用）
void files_init_instance_methods(void) {
    // 初始化文件方法表
    file_init_methods();

    // 注册文件实例方法元信息（同时注册运行时方法和编译期元信息）
    // 注意：make_native 的 arity 需要包含 receiver（+1）
    // f.read() / f.read(n) - 用户可见 0 或 1 个参数，实际 1 或 2 个（含 receiver）
    TypeKind read_params[] = {TYPE_INT};
    file_register_method("read", make_native(file_method_read, -1, "read"), TYPE_STRING, TYPE_UNKNOWN, NATIVE_VARARG(0, 1, 1, read_params, TYPE_ANY));
    // f.readline() - 用户可见 0 个参数，实际 1 个（含 receiver）
    file_register_method("readline", make_native(file_method_readline, 1, "readline"), TYPE_STRING, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
    // f.readlines() - 用户可见 0 个参数，实际 1 个（含 receiver）
    file_register_method("readlines", make_native(file_method_readlines, 1, "readlines"), TYPE_ARRAY, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
    // 返回 `Array[string]`（v3.2.6）：实现逐行 `str_copy` 装进数组 ⇒ 元素是 string，不是 any
    //   （原来注册成 `TYPE_ARRAY + TYPE_UNKNOWN`（裸 Array）⇒ `f.readlines()[0]` 是 any）。
    native_register_instance_method_return_spec("File", "readlines", &NATIVE_T_ARR_STRING);
    // f.write(string) - 用户可见 1 个参数，实际 2 个（含 receiver）
    TypeKind write_params[] = {TYPE_STRING};
    file_register_method("write", make_native(file_method_write, 2, "write"), TYPE_INT, TYPE_UNKNOWN, NATIVE_FIXED(write_params));
    // f.writeln(string) - 用户可见 1 个参数，实际 2 个（含 receiver）
    file_register_method("writeln", make_native(file_method_writeln, 2, "writeln"), TYPE_ANY, TYPE_UNKNOWN, NATIVE_FIXED(write_params));
    // 返回 `null`（v3.2.6）：实现是 `return val_null()`（注意与 f.write() 不同 —— 那个返回写入字节数 int）
    native_register_instance_method_return_spec("File", "writeln", &NATIVE_T_NULL);
    // f.seek(pos, whence) - 用户可见 1 或 2 个参数，实际 2 或 3 个（含 receiver）
    TypeKind seek_params[] = {TYPE_INT, TYPE_STRING};
    file_register_method("seek", make_native(file_method_seek, -1, "seek"), TYPE_INT, TYPE_UNKNOWN, NATIVE_VARARG(1, 2, 2, seek_params, TYPE_ANY));
    // f.tell() - 用户可见 0 个参数，实际 1 个（含 receiver）
    file_register_method("tell", make_native(file_method_tell, 1, "tell"), TYPE_INT, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
    // f.len() - 用户可见 0 个参数，实际 1 个（含 receiver）
    file_register_method("len", make_native(file_method_len, 1, "len"), TYPE_INT, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
    // f.eof() - 用户可见 0 个参数，实际 1 个（含 receiver）
    file_register_method("eof", make_native(file_method_eof, 1, "eof"), TYPE_BOOL, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
    // f.close() - 用户可见 0 个参数，实际 1 个（含 receiver）
    file_register_method("close", make_native(file_method_close, 1, "close"), TYPE_ANY, TYPE_UNKNOWN, NATIVE_FIXED_NONE(0));
    // 返回 `null`（v3.2.6）：实现是 `return val_null()`
    native_register_instance_method_return_spec("File", "close", &NATIVE_T_NULL);
}
