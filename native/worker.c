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
 * 每笔结果都用 dladdr() 从实际被调用的函数地址反查所属 ELF 映像，
 * 再读该**内存映像**的 NT_GNU_BUILD_ID（而不是按路径重读磁盘文件），
 * 因此即使读数为 0、库文件随后被替换或撤下，库来源仍是本轮实际执行的库。
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <link.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <sys/types.h>
#include <unistd.h>

typedef void (*tare_fn_t)(int32_t);
typedef int32_t (*convert_fn_t)(int32_t);

struct channel_ctx {
    char name[16];                 /* "A" / "B" */
    void *handle;                  /* 隔离模式: 本路句柄；混跑: RTLD_DEFAULT 解析 */
    tare_fn_t tare;
    convert_fn_t convert;
    char build_id[128];            /* 实际函数所属库的 Build ID（来自内存映像） */
};

/* 由已映射进本进程的 ELF 映像读取 GNU Build ID。
 * 关键：读的是内存中的映射映像，而不是按路径重新打开磁盘文件。插件库在装入后
 * 可能被原子替换或撤下，磁盘路径已指向别的文件；只有内存映像才代表本轮实际
 * 执行的代码与数据。ph/phnum 由 dl_iterate_phdr 报告（即映像里的程序头）。
 * 成功返回 0，hex 写入 out。 */
static int parse_build_id(const void *image_base, const ElfW(Phdr) *ph,
                          size_t phnum, char *out, size_t outsz) {
    const unsigned char *base = image_base;
    if (!base || !ph || memcmp(base, ELFMAG, SELFMAG) != 0) return -1;

    for (size_t i = 0; i < phnum; i++) {
        if (ph[i].p_type != PT_NOTE) continue;
        /* 映像中所有 PT_LOAD 段都按装入基址整体平移，PT_NOTE 的 vaddr
         * 就是它在映像里的地址；该段内容随所属 PT_LOAD 一起被映射。 */
        const unsigned char *buf = base + ph[i].p_vaddr;
        size_t sz = ph[i].p_filesz;
        size_t off = 0;
        while (off + sizeof(ElfW(Nhdr)) <= sz) {
            ElfW(Nhdr) nh;
            memcpy(&nh, buf + off, sizeof(nh));
            size_t name_end = off + sizeof(nh);
            size_t desc_off = name_end + ((nh.n_namesz + 3) & ~(size_t)3);
            size_t desc_end = desc_off + ((nh.n_descsz + 3) & ~(size_t)3);
            if (desc_end > sz) break;
            if (nh.n_type == NT_GNU_BUILD_ID && nh.n_namesz == 4 &&
                memcmp(buf + name_end, "GNU", 4) == 0) {
                size_t pos = 0;
                for (size_t k = 0; k < nh.n_descsz && pos + 2 < outsz; k++)
                    pos += (size_t)snprintf(out + pos, outsz - pos, "%02x", buf[desc_off + k]);
                if (pos < outsz) out[pos] = '\0';
                return 0;
            }
            off = desc_end;
        }
    }
    return -1;
}

struct phdr_lookup {
    const void *want_base;
    const ElfW(Phdr) *ph;
    size_t phnum;
};

static int find_phdr_cb(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    struct phdr_lookup *lookup = data;
    if ((const void *)info->dlpi_addr != lookup->want_base) return 0;
    lookup->ph = info->dlpi_phdr;
    lookup->phnum = info->dlpi_phnum;
    return 1; /* 已找到，停止遍历 */
}

/* 由实际函数地址反查其所属 ELF 映像的 Build ID */
static int build_id_of_addr(void *fn_addr, char *out, size_t outsz) {
    Dl_info info;
    if (dladdr(fn_addr, &info) == 0 || !info.dli_fbase) return -1;
    struct phdr_lookup lookup = {info.dli_fbase, NULL, 0};
    dl_iterate_phdr(find_phdr_cb, &lookup);
    return parse_build_id(info.dli_fbase, lookup.ph, lookup.phnum, out, outsz);
}

static int fd_identity(int fd, dev_t *dev, ino_t *ino) {
    struct stat st;
    if (fd < 0 || fstat(fd, &st) != 0) return -1;
    *dev = st.st_dev;
    *ino = st.st_ino;
    return 0;
}

/* 取文件路径当前的 (dev, ino)；仅用于从已加载对象名反查身份 */
static int path_identity(const char *path, dev_t *dev, ino_t *ino) {
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    *dev = st.st_dev;
    *ino = st.st_ino;
    return 0;
}

/* 已装入本进程的所有 ELF 对象（名字、身份、内存映像里的 Build ID） */
struct loaded_obj {
    char path[1024];
    const void *base;
    dev_t dev;
    ino_t ino;
    int has_id;
    char build_id[128];
};

struct obj_list {
    struct loaded_obj items[32];
    size_t n;
};

static int collect_obj_cb(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    struct obj_list *list = data;
    if (!info->dlpi_name || !info->dlpi_name[0]) return 0; /* 主程序 */
    if (list->n >= sizeof(list->items) / sizeof(list->items[0])) return 0;
    struct loaded_obj *o = &list->items[list->n];
    snprintf(o->path, sizeof(o->path), "%s", info->dlpi_name);
    o->base = (const void *)info->dlpi_addr;
    /* 名字是 /proc/self/fd/N（按 fd 装入）时 stat 路径即可，fd 仍打开着 */
    if (path_identity(o->path, &o->dev, &o->ino) != 0) {
        o->dev = 0;
        o->ino = 0;
    }
    o->has_id = parse_build_id((const void *)info->dlpi_addr, info->dlpi_phdr,
                               info->dlpi_phnum, o->build_id,
                               sizeof(o->build_id)) == 0;
    list->n++;
    return 0;
}

/* 按已装入对象名查找（dlopen("/proc/self/fd/N") 后 dlpi_name 即该路径） */
static const struct loaded_obj *find_loaded_name(const struct obj_list *list,
                                                 const char *name) {
    for (size_t i = 0; i < list->n; i++)
        if (strcmp(list->items[i].path, name) == 0)
            return &list->items[i];
    return NULL;
}

/* 按 inode 查找已装入对象（同一文件的硬链接在进程里只会映射一份） */
static const struct loaded_obj *find_loaded(const struct obj_list *list,
                                            dev_t dev, ino_t ino) {
    if (ino == 0) return NULL;
    for (size_t i = 0; i < list->n; i++)
        if (list->items[i].ino == ino && list->items[i].dev == dev)
            return &list->items[i];
    return NULL;
}

/* 清单项是否真的映射进本进程：/proc/self/maps 里存在该 inode 的映射区间。
 * 只认 inode，不认路径字符串——硬链接的第二个库名不会出现在 maps 里，
 * 但同一文件确实已被映射。 */
static int inode_is_mapped(dev_t want_dev, ino_t want_ino) {
    if (want_ino == 0) return 0;
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return 0;
    const unsigned int want_maj = major(want_dev), want_min = minor(want_dev);
    char line[2048];
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        unsigned long start, end, offset, ino_num;
        unsigned int maj, min;
        char perms[8];
        if (sscanf(line, "%lx-%lx %7s %lx %x:%x %lu",
                   &start, &end, perms, &offset, &maj, &min, &ino_num) != 7)
            continue;
        if (ino_num == (unsigned long)want_ino
            && maj == want_maj && min == want_min) {
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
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

    /* 装入插件。先把库文件打开，按 fd 装入（dlopen /proc/self/fd/N）：
     * 装入的是“打开那一刻”的文件映像，之后的原子替换或撤下都不会改变本进程
     * 实际执行的代码与零点；Build ID、清单核对也都以这个映像为准。
     * （普通路径的 dlopen 在装入后撤下文件时，若需重开映射也可能落空。） */
    void *handles[2] = {0};
    int lib_fds[2] = {-1, -1};
    if (strcmp(mode, "mixed") == 0) {
        for (size_t i = 0; i < n_libs; i++) {
            lib_fds[i] = open(lib_paths[i], O_RDONLY | O_CLOEXEC);
            if (lib_fds[i] < 0) {
                emit_error("dlopen", strerror(errno));
                return 1;
            }
            char fd_path[64];
            snprintf(fd_path, sizeof(fd_path), "/proc/self/fd/%d", lib_fds[i]);
            handles[i] = dlopen(fd_path, RTLD_NOW | RTLD_GLOBAL);
            if (!handles[i]) { emit_error("dlopen", dlerror()); return 1; }
        }
    } else {
        lib_fds[0] = open(lib_paths[0], O_RDONLY | O_CLOEXEC);
        if (lib_fds[0] < 0) {
            emit_error("dlopen", strerror(errno));
            return 1;
        }
        char fd_path[64];
        snprintf(fd_path, sizeof(fd_path), "/proc/self/fd/%d", lib_fds[0]);
        handles[0] = dlopen(fd_path, RTLD_NOW | RTLD_LOCAL);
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

    /* 登记清单：按每个 PID 实际装入的插件逐项列出。
     * 以装入 fd 的 inode 身份核对是否真的映射进本进程；两个库名若是同一文件的
     * 硬链接（同一 inode），本进程只映射了一份，只列先装的一项；若是内容相同的
     * 独立副本（不同 inode），则各自映射、各列一项且都标为已映射。 */
    struct obj_list loaded;
    loaded.n = 0;
    dl_iterate_phdr(collect_obj_cb, &loaded);

    char ready[4096];
    size_t pos = 0;
    pos += (size_t)snprintf(ready + pos, sizeof(ready) - pos,
                            "{\"pid\":%ld,\"mode\":\"%s\",\"loaded_libraries\":[",
                            (long)getpid(), mode);
    size_t emitted = 0;
    for (size_t i = 0; i < n_libs; i++) {
        const char *path = lib_paths[i];
        const char *chan = (strcmp(mode, "mixed") == 0) ? chan_names[i] : isolated_chan;
        dev_t dev;
        ino_t ino;
        int have_id = fd_identity(lib_fds[i], &dev, &ino) == 0;
        /* 本路装入对象即 dl_iterate_phdr 中名字为 /proc/self/fd/<fd> 的映像 */
        char fd_name[64];
        snprintf(fd_name, sizeof(fd_name), "/proc/self/fd/%d", lib_fds[i]);
        const struct loaded_obj *obj = find_loaded_name(&loaded, fd_name);
        if (!obj && have_id) obj = find_loaded(&loaded, dev, ino);
        int mapped = have_id && inode_is_mapped(dev, ino);
        int duplicate = 0;
        for (size_t j = 0; j < i; j++) {
            dev_t pdev;
            ino_t pino;
            if (have_id && fd_identity(lib_fds[j], &pdev, &pino) == 0
                && pdev == dev && pino == ino) {
                duplicate = 1;   /* 与前一项是同一文件（硬链接），不重复列项 */
                break;
            }
        }
        if (duplicate) continue;
        /* Build ID 取自内存映像（映射到的那个文件），而不是重新读磁盘路径 */
        char bid[128] = {0};
        if (obj && obj->has_id) snprintf(bid, sizeof(bid), "%s", obj->build_id);
        char esc[1100];
        json_escape(path, esc, sizeof(esc));
        pos += (size_t)snprintf(ready + pos, sizeof(ready) - pos,
            "%s{\"channel\":\"%s\",\"path\":\"%s\",\"build_id\":\"%s\",\"mapped\":%s}",
            emitted++ ? "," : "", chan, esc, bid,
            mapped ? "true" : "false");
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
