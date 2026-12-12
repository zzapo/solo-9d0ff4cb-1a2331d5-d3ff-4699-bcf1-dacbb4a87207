# 拉压台测力探头试跑服务

## 背景与问题根因

拉压台把 A、B 两款测力探头的插件装在一起后，对 A 去皮，B 的读数也跟着变。
根因是 **ELF 同名全局符号介入（symbol interposition）**：

- 两套插件导出完全相同的全局符号 `probe_tare` / `probe_convert`；
- 混跑（同一进程、`RTLD_GLOBAL` 装入）时，glibc 动态链接器按**装入顺序**
  把同名符号解析到**最先装入**的那个库，后装库的同名函数永远不会被调用；
- 两路拿到的是同一个函数地址，零点又是该库内部的静态变量，于是
  “给 A 去皮”实际上改了先装库的零点，B 的换算结果一起被污染。

本服务把该现象做成可重复的**试跑 API**，并提供隔离模式作为对照。

## 规则约定

| 项 | A 插件 | B 插件 |
|---|---|---|
| 换算倍率 | 2 | 3 |
| 库文件 | `lib/libprobe_a.so` | `lib/libprobe_b.so` |
| Build ID（固定） | `aaaa…aaaa`（20 字节） | `bbbb…bbbb`（20 字节） |

- 每轮试跑启动全新 worker 进程，两路零点初值均为 **0**；
- **混跑 mixed**：两套库按请求指定的 `load_order` 装进同一进程，
  两路实际都调用先装库的同名函数（同一进程号、同一 Build ID）；
- **隔离 isolated**：每路一个独立进程，只装入自己的库（`RTLD_LOCAL`），
  交错执行去皮/换算时各自保留零点；
- 每笔操作都返回**执行进程号 `pid`** 与**实际执行函数所属库的
  `function_build_id`**；换算操作还返回读数 `reading`。
  Build ID 由 worker 用 `dladdr()` 从**实际被调用的函数地址**反查所属
  ELF **内存映像**，再解析该映像的 `NT_GNU_BUILD_ID` 得到——即使读数为 0，
  库来源也是实测的，而不是按通道名推断；
- **库归属以装入时刻为准**：worker 先 `open()` 库文件再按 fd 装入，之后磁盘上
  的原子替换、撤下都不改变本轮的代码与零点，逐笔 `function_build_id` 与报告
  清单始终指向本轮实际装入的那个 Build ID。例如先装 A 混跑、以原码 4 给 A 去皮，
  再用 B 的独立副本原子替换磁盘上的 A：旧轮继续读原码 10 仍是 12、归属 A；
  撤下 A 文件后旧轮读原码 4 仍得 0、仍归属 A；替换后另开新一轮（不必等旧轮结束）
  读原码 10 得 30、归属 B；
- 试跑报告的 `loaded_libraries` 按**每个 PID 实际装入的插件**逐项列出，
  是否已映射经 `/proc/self/maps` 按文件身份（inode）核对：
  - 两个库名是同一文件的**硬链接**时，进程只映射一份，混跑只列先装的一项，
    隔离时两个 PID 各列一项；
  - 两个文件是内容相同的**独立副本**时（不同 inode），混跑列两项且都标为已映射。

标准操作序列（两路按 A、B 顺序先读原码 10，用原码 4 给 A 去皮，再各读原码 10）：

| 模式 / 装载顺序 | 四次换算读数 | 每笔调用实际所属库 |
|---|---|---|
| 混跑，A 先装 | **20, 20, 12, 12** | 全部 A |
| 混跑，B 先装 | 30, 30, 18, 18 | 全部 B |
| 隔离 | **20, 30, 12, 30** | A 路→A，B 路→B |

## 目录结构

```
.
├── app/                    Python 服务（仅标准库）
│   ├── server.py           HTTP 服务：POST /api/runs、GET /healthz
│   ├── runner.py           probe_worker 子进程编排与请求校验
│   └── build_id.py         纯 Python ELF Build ID 读取（服务侧核对）
├── native/                 Linux ELF 样例源码
│   ├── probe.h             插件 ABI
│   ├── probe_a.c           A 插件（倍率 2，固定 Build ID）
│   ├── probe_b.c           B 插件（倍率 3，固定 Build ID）
│   └── worker.c            试跑执行器 probe_worker（dlopen/dlsym/dladdr）
├── lib/                    构建产物：两套 .so
├── bin/                    构建产物：probe_worker（Linux ELF）
├── examples/               混跑/隔离请求样例
├── tests/test_trial.py     21 项端到端测试
├── Makefile
├── Dockerfile
└── docker-compose.yml
```

## 本地构建与运行

```bash
make                          # 构建 lib/*.so 与 bin/probe_worker（Linux ELF）
python3 -m app.server         # 启动服务，监听 0.0.0.0:8080
python3 -m unittest tests.test_trial -v   # 运行测试（21 项）
bash scripts/demo.sh          # 端到端演示（服务启动后另开终端执行）
```

## 通过 Docker Compose 启动

```bash
docker compose up --build     # 镜像内完成 make 构建并启动服务
curl http://127.0.0.1:8080/healthz
```

## API

### `POST /api/runs` —— 提交一轮试跑

请求字段：

- `mode`：`"mixed"`（混跑）或 `"isolated"`（隔离）；
- `load_order`：`["A","B"]` 的一个排列，指定插件装载顺序；
- `operations`：按顺序执行的操作数组，每项为
  `{"channel": "A"|"B", "operation": "tare"|"convert", "raw_code": <整数>}`。

```bash
curl -s -X POST http://127.0.0.1:8080/api/runs \
  -H 'Content-Type: application/json' \
  --data-binary @examples/mixed_a_first.json
```

混跑（A 先装）响应（节选）：

```json
{
  "mode": "mixed",
  "load_order": ["A", "B"],
  "processes": [172],
  "loaded_libraries": [
    {"pid": 172, "channel": "A", "path": ".../libprobe_a.so",
     "build_id": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa", "mapped": true},
    {"pid": 172, "channel": "B", "path": ".../libprobe_b.so",
     "build_id": "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb", "mapped": true}
  ],
  "operations": [
    {"seq": 0, "channel": "A", "operation": "convert", "raw_code": 10,
     "pid": 172, "function_build_id": "aaaa...", "reading": 20},
    {"seq": 1, "channel": "B", "operation": "convert", "raw_code": 10,
     "pid": 172, "function_build_id": "aaaa...", "reading": 20},
    {"seq": 2, "channel": "A", "operation": "tare", "raw_code": 4,
     "pid": 172, "function_build_id": "aaaa..."},
    {"seq": 3, "channel": "A", "operation": "convert", "raw_code": 10,
     "pid": 172, "function_build_id": "aaaa...", "reading": 12},
    {"seq": 4, "channel": "B", "operation": "convert", "raw_code": 10,
     "pid": 172, "function_build_id": "aaaa...", "reading": 12}
  ]
}
```

注意 seq 1、4 是 **B 通道**的操作，但 `function_build_id` 是 A 库——
这就是“给 A 去皮、B 读数跟着变”的直接证据。隔离模式下两路 `pid` 不同，
各自操作的 Build ID 分别指向自己的库，读数为 20、30、12、30。

### `GET /healthz`

返回 worker 路径与两套插件库的倍率、Build ID（服务侧独立解析 ELF 核对）。

## 直接使用 ELF 执行器（不经过服务）

```bash
# 混跑：--lib 顺序即装载顺序
printf 'OP\tA\tconvert\t10\nOP\tB\tconvert\t10\n' \
  | ./bin/probe_worker mixed --lib A:$PWD/lib/libprobe_a.so \
                             --lib B:$PWD/lib/libprobe_b.so

# 隔离：每路一个进程
printf 'OP\tB\tconvert\t10\n' \
  | ./bin/probe_worker isolated --channel B --lib $PWD/lib/libprobe_b.so
```

## 设计说明

- worker 与服务之间用 stdin/stdout 上的 TSV 行协议（`READY`/`RESULT`/`ERROR`），
  无第三方依赖；HTTP API 本身完全使用 JSON；
- 混跑模式下每个 `--lib` 都先 `open()`、再 `dlopen("/proc/self/fd/N")`
  以 `RTLD_GLOBAL` 装入，装载顺序与符号介入规则不变，但本轮被钉在打开时的
  文件映像上，磁盘替换/撤下不会让旧轮“改换门庭”；
- 隔离模式下服务按操作顺序把请求交错分发到两个长驻 worker 进程，
  每路库只 `dlopen` 在自己的进程里，符号经本路句柄解析；
- 固定 Build ID 通过链接参数 `-Wl,--build-id=0x…` 写入，
  可用 `readelf -n lib/*.so` 复核。
