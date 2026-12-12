/*
 * probe_worker —— 试跑执行器（Linux ELF，随服务交付）
 *
 * 两种模式：
 *   混跑 mixed:  A、B 两套插件装进同一个进程，按 --lib 给定的顺序
 *                以 RTLD_GLOBAL 装入；符号经 dlsym(RTLD_DEFAULT, ...)
 *                解析，动态链接器把同名全局符号解析到最先装入的库，
 *                即两路实际都调用先装库的同名函数（符号介入）。
 *   隔离 isolated: 每个通道在自己的进程里只装入本路插件（RTLD_LOCAL），
 *                句柄内解析符号，各自保留独立零点。
 *
 * 进程通过 stdin/stdout 上的行协议与服务通信：
 *   请求行:  OP<TAB>channel<TAB>tare|convert<TAB>raw_code
 *   就绪行:  READY<TAB>json
 *   结果行:  RESULT<TAB>json
 *   错误行:  ERROR<TAB>json
 *
 * 每笔结果都用 dladdr() 从实际被调用的函数地址反查所属映射文件，
 * 再解析该 ELF 的 NT_GNU_BUILD_ID，因此即使读数为 0，
 * 库来源也是从实际调用确定的，而不是按通道名推断。
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

typedef void (*tare_fn_t)(int32_t);
typedef int32_t (*convert_fn_t)(int32_t);

struct channel_ctx {
    char name[16];                 /* "A" / "B" */
    void *handle;                  /* 隔离模式: 本路句柄；混跑: RTLD_DEFAULT 解析 */
    tare_fn_t tare;
    convert_fn_t convert;
    char build_id[128];            /* 实际函数所属库的 Build ID（来自函数地址） */
};

/* 解析 ELF 文件的 GNU Build ID，成功返回 0，hex 写入 out（不含 0x 前缀） */
static int read_build_id(const char *path, char *out, size_t outsz) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;

    unsigned char ident[EI_NIDENT];
    ssize_t n = read(fd, ident, EI_NIDENT);
    if (n != EI_NIDENT || memcmp(ident, ELFMAG, SELFMAG) != 0) {
        close(fd);
        return -1;
    }

    int rc = -1;
    if (ident[EI_CLASS] == ELFCLASS64) {
        Elf64_Ehdr eh;
        if (lseek(fd, 0, SEEK_SET) < 0 || read(fd, &eh, sizeof(eh)) != (ssize_t)sizeof(eh))
            goto out;
        size_t phsz = (size_t)eh.e_phentsize * eh.e_phnum;
        Elf64_Phdr *ph = malloc(phsz);
        if (!ph) goto out;
        if (pread(fd, ph, phsz, eh.e_phoff) != (ssize_t)phsz) goto free_out;

        for (int i = 0; i < eh.e_phnum; i++) {
            if (ph[i].p_type != PT_NOTE) continue;
            size_t sz = ph[i].p_filesz;
            unsigned char *buf = malloc(sz);
            if (!buf) continue;
            if (pread(fd, buf, sz, ph[i].p_offset) != (ssize_t)sz) { free(buf); continue; }
            size_t off = 0;
            while (off + sizeof(Elf64_Nhdr) <= sz) {
                Elf64_Nhdr nh;
                memcpy(&nh, buf + off, sizeof(nh));
                size_t name_end = off + sizeof(Elf64_Nhdr);
                size_t desc_off = name_end + ((nh.n_namesz + 3) & ~(size_t)3);
                size_t desc_end = desc_off + ((nh.n_descsz + 3) & ~(size_t)3);
                if (desc_end > sz) break;
                if (nh.n_type == NT_GNU_BUILD_ID && nh.n_namesz == 4 &&
                    name_end + 4 <= sz && memcmp(buf + name_end, "GNU", 4) == 0) {
                    size_t pos = 0;
                    for (size_t k = 0; k < nh.n_descsz && pos + 2 < outsz; k++)
                        pos += (size_t)snprintf(out + pos, outsz - pos, "%02x", buf[desc_off + k]);
                    if (pos < outsz) out[pos] = '\0';
                    rc = 0;
                    free(buf);
                    goto free_out;
                }
                off = desc_end;
            }
            free(buf);
        }
free_out:
        free(ph);
    }
out:
    close(fd);
    return rc;
}

/* 由实际函数地址反查其所属 ELF 的 Build ID */
static int build_id_of_addr(void *fn_addr, char *out, size_t outsz) {
    Dl_info info;
    if (dladdr(fn_addr, &info) == 0 || !info.dli_fname) return -1;
    return read_build_id(info.dli_fname, out, outsz);
}

/* 从 /proc/self/maps 取本进程实际映射过的文件路径（去重，保序） */
static int mapped_files(char ***paths, size_t *count) {
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return -1;
    char line[2048];
    size_t cap = 8, n = 0;
    char **arr = calloc(cap, sizeof(char *));
    if (!arr) { fclose(f); return -1; }
    while (fgets(line, sizeof(line), f)) {
        char *slash = strchr(line, '/');
        if (!slash) continue;
        char *sp = strchr(slash, '\n');
        if (sp) *sp = '\0';
        int seen = 0;
        for (size_t i = 0; i < n; i++)
            if (strcmp(arr[i], slash) == 0) { seen = 1; break; }
        if (seen) continue;
        if (n == cap) {
            cap *= 2;
            char **tmp = realloc(arr, cap * sizeof(char *));
            if (!tmp) break;
            arr = tmp;
        }
        arr[n++] = strdup(slash);
    }
    fclose(f);
    *paths = arr;
    *count = n;
    return 0;
}

static int file_is_mapped(const char *path, char **paths, size_t n) {
    for (size_t i = 0; i < n; i++)
        if (strcmp(paths[i], path) == 0) return 1;
    return 0;
}

/* JSON 字符串转义（库路径是受控输入，这里做基本转义） */
static void json_escape(const char *s, char *out, size_t outsz) {
    size_t pos = 0;
    for (size_t i = 0; s[i] && pos + 2 < outsz; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') { if (pos + 2 >= outsz) break; out[pos++] = '\\'; out[pos++] = c; }
        else if (c < 0x20) pos += (size_t)snprintf(out + pos, outsz - pos, "\\u%04x", c);
        else out[pos++] = (char)c;
    }
    out[pos] = '\0';
}

static void emit_error(const char *stage, const char *detail) {
    char esc[1024];
    json_escape(detail ? detail : "", esc, sizeof(esc));
    printf("ERROR\t{\"stage\":\"%s\",\"message\":\"%s\"}\n", stage, esc);
    fflush(stdout);
}

static void usage(const char *argv0) {
    fprintf(stderr,
        "用法:\n"
        "  混跑:   %s mixed --lib A:/path/libprobe_a.so --lib B:/path/libprobe_b.so\n"
        "          (--lib 顺序即插件装载顺序)\n"
        "  隔离:   %s isolated --channel A --lib /path/libprobe_a.so\n",
        argv0, argv0);
}

int main(int argc, char **argv) {
    if (argc < 2) { usage(argv[0]); return 2; }
    const char *mode = argv[1];

    char chan_names[2][16] = {{0}};
    char lib_paths[2][1024] = {{0}};
    size_t n_libs = 0;
    char isolated_chan[16] = {0};

    if (strcmp(mode, "mixed") == 0) {
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--lib") == 0 && i + 1 < argc && n_libs < 2) {
                char *colon = strchr(argv[++i], ':');
                if (!colon || colon == argv[i]) { emit_error("args", "--lib 需要 通道:路径"); return 2; }
                size_t nl = (size_t)(colon - argv[i]);
                if (nl >= sizeof(chan_names[0])) { emit_error("args", "通道名过长"); return 2; }
                memcpy(chan_names[n_libs], argv[i], nl);
                chan_names[n_libs][nl] = '\0';
                strncpy(lib_paths[n_libs], colon + 1, sizeof(lib_paths[n_libs]) - 1);
                n_libs++;
            } else {
                usage(argv[0]);
                return 2;
            }
        }
        if (n_libs != 2) { emit_error("args", "混跑需要两个 --lib"); return 2; }
    } else if (strcmp(mode, "isolated") == 0) {
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--channel") == 0 && i + 1 < argc) {
                strncpy(isolated_chan, argv[++i], sizeof(isolated_chan) - 1);
            } else if (strcmp(argv[i], "--lib") == 0 && i + 1 < argc) {
                strncpy(lib_paths[0], argv[++i], sizeof(lib_paths[0]) - 1);
            } else {
                usage(argv[0]);
                return 2;
            }
        }
        if (!isolated_chan[0] || !lib_paths[0][0]) {
            emit_error("args", "隔离模式需要 --channel 与 --lib");
            return 2;
        }
        n_libs = 1;
    } else {
        usage(argv[0]);
        return 2;
    }

    /* 装入插件 */
    void *handles[2] = {0};
    if (strcmp(mode, "mixed") == 0) {
        for (size_t i = 0; i < n_libs; i++) {
            handles[i] = dlopen(lib_paths[i], RTLD_NOW | RTLD_GLOBAL);
            if (!handles[i]) { emit_error("dlopen", dlerror()); return 1; }
        }
    } else {
        handles[0] = dlopen(lib_paths[0], RTLD_NOW | RTLD_LOCAL);
        if (!handles[0]) { emit_error("dlopen", dlerror()); return 1; }
    }

    /* 为每个通道解析符号并建立上下文 */
    struct channel_ctx ctx[2];
    memset(ctx, 0, sizeof(ctx));
    size_t n_chan = (strcmp(mode, "mixed") == 0) ? 2 : 1;

    for (size_t c = 0; c < n_chan; c++) {
        const char *src = (strcmp(mode, "mixed") == 0) ? chan_names[c] : isolated_chan;
        size_t srclen = strlen(src);
        if (srclen >= sizeof(ctx[c].name)) { emit_error("args", "通道名过长"); return 2; }
        memcpy(ctx[c].name, src, srclen + 1);
        if (strcmp(mode, "mixed") == 0) {
            ctx[c].handle = RTLD_DEFAULT; /* 全局作用域：同名符号解析到最先装入的库 */
        } else {
            ctx[c].handle = handles[0];
        }
        dlerror();
        ctx[c].tare = (tare_fn_t)dlsym(ctx[c].handle, "probe_tare");
        char *err = dlerror();
        if (err || !ctx[c].tare) { emit_error("dlsym", err ? err : "probe_tare 未找到"); return 1; }
        ctx[c].convert = (convert_fn_t)dlsym(ctx[c].handle, "probe_convert");
        err = dlerror();
        if (err || !ctx[c].convert) { emit_error("dlsym", err ? err : "probe_convert 未找到"); return 1; }
        if (build_id_of_addr((void *)ctx[c].tare, ctx[c].build_id, sizeof(ctx[c].build_id)) != 0) {
            emit_error("build_id", "无法从函数地址确定 Build ID");
            return 1;
        }
    }

    /* 就绪行：列出实际装入且已映射进进程的插件库 + 每路解析到的函数来源 */
    char **mapped = NULL;
    size_t nmapped = 0;
    mapped_files(&mapped, &nmapped);

    char ready[4096];
    size_t pos = 0;
    pos += (size_t)snprintf(ready + pos, sizeof(ready) - pos,
                            "{\"pid\":%ld,\"mode\":\"%s\",\"loaded_libraries\":[",
                            (long)getpid(), mode);
    size_t n_load = (strcmp(mode, "mixed") == 0) ? n_libs : 1;
    for (size_t i = 0; i < n_load; i++) {
        const char *lp = lib_paths[i];
        char bid[128] = {0};
        read_build_id(lp, bid, sizeof(bid));
        char esc[1100];
        json_escape(lp, esc, sizeof(esc));
        pos += (size_t)snprintf(ready + pos, sizeof(ready) - pos,
            "%s{\"channel\":\"%s\",\"path\":\"%s\",\"build_id\":\"%s\",\"mapped\":%s}",
            i ? "," : "",
            strcmp(mode, "mixed") == 0 ? chan_names[i] : isolated_chan,
            esc, bid, file_is_mapped(lp, mapped, nmapped) ? "true" : "false");
    }
    pos += (size_t)snprintf(ready + pos, sizeof(ready) - pos, "],\"resolved_symbols\":[");
    for (size_t c = 0; c < n_chan; c++) {
        pos += (size_t)snprintf(ready + pos, sizeof(ready) - pos,
            "%s{\"channel\":\"%s\",\"function_build_id\":\"%s\"}",
            c ? "," : "", ctx[c].name, ctx[c].build_id);
    }
    pos += (size_t)snprintf(ready + pos, sizeof(ready) - pos, "]}");
    printf("READY\t%s\n", ready);
    fflush(stdout);
    for (size_t i = 0; i < nmapped; i++) free(mapped[i]);
    free(mapped);

    /* 操作循环 */
    char line[256];
    while (fgets(line, sizeof(line), stdin)) {
        char *op = strtok(line, "\t\n");
        char *chan = strtok(NULL, "\t\n");
        char *kind = strtok(NULL, "\t\n");
        char *raw_s = strtok(NULL, "\t\n");
        if (!op || strcmp(op, "OP") != 0 || !chan || !kind || !raw_s) {
            emit_error("protocol", "请求行格式: OP<TAB>通道<TAB>tare|convert<TAB>原码");
            continue;
        }
        char *endp = NULL;
        long raw = strtol(raw_s, &endp, 10);
        if (endp == raw_s || *endp != '\0') { emit_error("protocol", "原码必须是整数"); continue; }

        struct channel_ctx *target = NULL;
        for (size_t c = 0; c < n_chan; c++)
            if (strcmp(ctx[c].name, chan) == 0) { target = &ctx[c]; break; }
        if (!target) { emit_error("protocol", "未知通道"); continue; }

        /* 每笔都从实际函数地址重新反查 Build ID，读数为 0 也不例外 */
        char bid[128];
        if (strcmp(kind, "tare") == 0) {
            target->tare((int32_t)raw);
            if (build_id_of_addr((void *)target->tare, bid, sizeof(bid)) != 0) {
                emit_error("build_id", "dladdr 反查失败"); continue;
            }
            printf("RESULT\t{\"pid\":%ld,\"channel\":\"%s\",\"operation\":\"tare\","
                   "\"raw_code\":%ld,\"function_build_id\":\"%s\"}\n",
                   (long)getpid(), chan, raw, bid);
        } else if (strcmp(kind, "convert") == 0) {
            int32_t reading = target->convert((int32_t)raw);
            if (build_id_of_addr((void *)target->convert, bid, sizeof(bid)) != 0) {
                emit_error("build_id", "dladdr 反查失败"); continue;
            }
            printf("RESULT\t{\"pid\":%ld,\"channel\":\"%s\",\"operation\":\"convert\","
                   "\"raw_code\":%ld,\"reading\":%d,\"function_build_id\":\"%s\"}\n",
                   (long)getpid(), chan, raw, (int)reading, bid);
        } else {
            emit_error("protocol", "操作必须是 tare 或 convert");
            continue;
        }
        fflush(stdout);
    }

    for (size_t i = 0; i < n_libs; i++) if (handles[i]) dlclose(handles[i]);
    return 0;
}
