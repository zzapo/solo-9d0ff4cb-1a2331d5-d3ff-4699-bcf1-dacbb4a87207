FROM debian:bookworm-slim

# 构建工具链 + 运行服务所需的 python3（服务本身仅用标准库）
RUN apt-get update && apt-get install -y --no-install-recommends \
        gcc libc6-dev make python3 ca-certificates \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /app
COPY . /app

# 容器内构建 Linux ELF 样例：libprobe_a.so / libprobe_b.so / probe_worker
RUN make clean && make \
    && chmod +x scripts/demo.sh

ENV PROBE_HOST=0.0.0.0 \
    PROBE_PORT=8080
EXPOSE 8080

HEALTHCHECK --interval=10s --timeout=3s --retries=3 \
    CMD python3 -c "import urllib.request,sys; sys.exit(0 if urllib.request.urlopen('http://127.0.0.1:8080/healthz', timeout=3).status==200 else 1)"

CMD ["python3", "-m", "app.server"]
