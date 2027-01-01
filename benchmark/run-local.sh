#!/usr/bin/env bash
# 通用本地 HttpArena 压测入口：复用官方 benchmark.sh 的 profile 目录、工具适配器
# 与结果校验，仅在仓库外工作区注入本地 server 生命周期，避免 Docker 与子模块改造。

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC_DIR_DEFAULT="$(cd "$SCRIPT_DIR/.." && pwd)"

PROFILES_ARG="${PROFILES:-auto}"
VARIANTS="${VARIANTS:-epoll,sock-uring}"
SRC_DIR="${SRC_DIR:-$SRC_DIR_DEFAULT}"
ARENA_DIR="${ARENA_DIR:-$SRC_DIR/benchmark/HttpArena}"
WORK_DIR="${WORK_DIR:-$HOME/httplib-local-bench}"
VCPKG_ROOT="${VCPKG_ROOT:-$HOME/vcpkg}"
RUNS="${RUNS:-2}"
DURATION="${DURATION:-}"
WARMUP="${WARMUP:-}"
COOLDOWN_TEST="${COOLDOWN_TEST:-2}"
COOLDOWN_RUN="${COOLDOWN_RUN:-0}"
THREADS="${THREADS:-}"
SERVER_CPUS="${SERVER_CPUS:-}"
LOAD_CPUS="${LOAD_CPUS:-}"
LOADGEN="${LOADGEN:-auto}"
STRACE="${STRACE:-0}"
SKIP_SYNC="${SKIP_SYNC:-0}"
SKIP_BUILD="${SKIP_BUILD:-0}"
EXTRA_CMAKE_ARGS="${EXTRA_CMAKE_ARGS:-}"
VARIANTS_CONF="${VARIANTS_CONF:-}"

declare -A VARIANT_ARGS=(
    [epoll]="-DHTTPLIB_ENABLED_IO_URING_SOCKETS=OFF"
    [sock-uring]="-DHTTPLIB_ENABLED_IO_URING_SOCKETS=ON"
)

usage() {
    cat <<'EOF'
用法: benchmark/run-local.sh [选项]

复用 HttpArena 官方 driver 在本地跑任意 profile 与任意编译配置对照。
默认 auto 会按本机可用的压测工具过滤 httplib 订阅的 profile；
构建、结果与生成的 host profile 全部位于 ~/httplib-local-bench（仓库外）。

选项（均可用同名大写环境变量设置）:
  --profiles <csv|all|auto>     默认 auto；all = meta.json 全部订阅项；
                                csv = 任意官方 profile 名，逗号分隔
  --variants <csv>              默认 epoll,sock-uring
  --variant <NAME>=<cmake args> 追加/覆盖编译变体，可重复；
                                也支持 VARIANT_<NAME>_ARGS 或 VARIANTS_CONF(name|args)
  --src <dir>                   httplib 仓库根（默认脚本上级目录）
  --arena <dir>                 HttpArena 目录（默认 $SRC/benchmark/HttpArena）
  --work-dir <dir>              工作区（默认 ~/httplib-local-bench）
  --runs N                      每 profile 测量轮数（默认 2，官方 best-of-N）
  --duration Ns                 覆盖全部 profile 时长（默认由官方 profiles.sh 决定）
  --warmup N                    每轮预热次数（默认由官方 profiles.sh 决定）
  --cooldown N                  每 profile 前冷却秒数（默认 2）
  --threads N                   压测线程数（默认按 --load-cpus 核数）
  --server-cpus <cpuset>        服务端绑核（默认前半核）
  --load-cpus <cpuset>          压测端绑核（默认后半核）
  --loadgen auto|native|docker  auto/native 用本机工具；docker 走官方镜像
  --build-args "<cmake args>"   追加给所有变体的 CMake 参数
  --strace                      服务端加 strace（诊断用，会明显变慢）
  --no-sync / --no-build        跳过源码同步 / 跳过编译
  -h, --help                    显示本帮助

结果始终以官方 --save 写入工作区 results-hosts/local，并按变体归档到 work-dir/results。

内置变体: epoll, sock-uring；自定义示例:
  ./benchmark/run-local.sh --variant http2="-DHTTPLIB_ENABLED_HTTP2=ON" \
      --variants epoll,http2 --profiles json-tls,static-tls

本机自编译的压测工具可放进 $WORK_DIR/bin（自动加入 PATH）。
压测工具缺失时的安装提示:
  apt install wrk                         # wrk（json-tls / static-tls）
  docker build -f docker/gcannon.Dockerfile docker -t gcannon:latest
  docker build -f docker/h2load.Dockerfile docker -t h2load:1.69.0
  docker build -f docker/h2load-h3.Dockerfile docker -t h2load-h3:local
  docker build -f docker/zrk.Dockerfile docker -t zrk:local
EOF
}

die() { echo "[local-bench] ERROR: $*" >&2; cleanup; exit 1; }
info() { echo "[local-bench] $*"; }

while [ $# -gt 0 ]; do
    case "$1" in
        -h|--help) usage; exit 0 ;;
        --profiles) PROFILES_ARG="$2"; shift 2 ;;
        --variants) VARIANTS="$2"; shift 2 ;;
        --variant)
            [[ "$2" == *"="* ]] || die "--variant 需要 NAME=<cmake args> 形式: $2"
            VARIANT_ARGS["${2%%=*}"]="${2#*=}"
            shift 2
            ;;
        --src) SRC_DIR="$2"; shift 2 ;;
        --arena) ARENA_DIR="$2"; shift 2 ;;
        --work-dir) WORK_DIR="$2"; shift 2 ;;
        --runs) RUNS="$2"; shift 2 ;;
        --duration) DURATION="$2"; shift 2 ;;
        --warmup) WARMUP="$2"; shift 2 ;;
        --cooldown) COOLDOWN_TEST="$2"; shift 2 ;;
        --threads) THREADS="$2"; shift 2 ;;
        --server-cpus) SERVER_CPUS="$2"; shift 2 ;;
        --load-cpus) LOAD_CPUS="$2"; shift 2 ;;
        --loadgen) LOADGEN="$2"; shift 2 ;;
        --build-args) EXTRA_CMAKE_ARGS="$2"; shift 2 ;;
        --strace) STRACE=1; shift ;;
        --no-sync) SKIP_SYNC=1; shift ;;
        --no-build) SKIP_BUILD=1; shift ;;
        *) die "未知参数: $1（用 -h 查看用法）" ;;
    esac
done

# VARIANT_<NAME>_ARGS / VARIANTS_CONF 作为 --variant 的等价声明入口。
for name in "${!VARIANT_ARGS[@]}"; do
    [[ "$name" =~ ^[A-Za-z0-9_]+$ ]] || continue
    upper=$(echo "$name" | tr '[:lower:]' '[:upper:]')
    var="VARIANT_${upper}_ARGS"
    [ -n "${!var:-}" ] && VARIANT_ARGS["$name"]="${!var}"
done
if [ -n "$VARIANTS_CONF" ]; then
    [ -f "$VARIANTS_CONF" ] || die "VARIANTS_CONF 不存在: $VARIANTS_CONF"
    while IFS='|' read -r name args; do
        [[ "$name" =~ ^[A-Za-z0-9_-]+$ ]] || continue
        [ -n "${args:-}" ] && VARIANT_ARGS["$name"]="$args"
    done < "$VARIANTS_CONF"
fi

[[ "$LOADGEN" == auto || "$LOADGEN" == native || "$LOADGEN" == docker ]] \
    || die "--loadgen 必须是 auto|native|docker"

# ── 前置检查 ────────────────────────────────────────────────────────────────
for cmd in cmake rsync taskset timeout python3 awk sed; do
    command -v "$cmd" >/dev/null 2>&1 || die "缺少 $cmd；请先安装构建与压测基础工具"
done

TOOLCHAIN="$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"
[ -f "$TOOLCHAIN" ] || die "找不到 vcpkg 工具链: $TOOLCHAIN（设置 VCPKG_ROOT）"

if [ -x "$HOME/gcc14/usr/bin/g++-14" ]; then
    CC="$HOME/gcc14/usr/bin/gcc-14"
    CXX="$HOME/gcc14/usr/bin/g++-14"
else
    CC="${CC:-$(command -v gcc)}"
    CXX="${CXX:-$(command -v g++)}"
fi
[ -n "$CC" ] && [ -n "$CXX" ] || die "找不到 C/C++ 编译器"

[ -f /usr/include/liburing.h ] || die "缺少 liburing-dev（sudo apt install liburing-dev liburing2）"
ldconfig -p 2>/dev/null | grep -q 'liburing\.so' \
    || die "缺少 liburing.so（sudo apt install liburing2）"

[ -f "$ARENA_DIR/scripts/benchmark.sh" ] || die "找不到 HttpArena: $ARENA_DIR（git submodule update --init benchmark/HttpArena）"
[ -f "$ARENA_DIR/frameworks/httplib/main.cxx" ] || die "找不到 httplib 压测入口: $ARENA_DIR/frameworks/httplib/main.cxx"
[ -f "$ARENA_DIR/data/dataset.json" ] && [ -f "$ARENA_DIR/certs/server.crt" ] \
    || die "HttpArena 缺少 data/dataset.json 或 certs/server.crt"

if [ "$STRACE" = "1" ]; then
    command -v strace >/dev/null 2>&1 || die "--strace 需要 strace（sudo apt install strace）"
fi

CORES="$(nproc)"
cpu_count_of() {
    python3 - "$1" "$CORES" <<'PY'
import sys
spec, total = sys.argv[1], int(sys.argv[2])
cpus = set()
for part in spec.split(','):
    if '-' in part:
        a, b = part.split('-', 1)
        cpus.update(range(int(a), min(int(b), total - 1) + 1))
    else:
        v = int(part)
        if 0 <= v < total:
            cpus.add(v)
print(len(cpus) or 1)
PY
}
if [ -z "$SERVER_CPUS" ]; then
    if [ "$CORES" -ge 6 ]; then SERVER_CPUS="0-$((CORES / 2 - 1))"; else SERVER_CPUS="0-$((CORES - 1))"; fi
fi
if [ -z "$LOAD_CPUS" ]; then
    if [ "$CORES" -ge 6 ]; then LOAD_CPUS="$((CORES / 2))-$((CORES - 1))"; else LOAD_CPUS="$SERVER_CPUS"; fi
fi
[ -n "$THREADS" ] || THREADS="$(cpu_count_of "$LOAD_CPUS")"
if [[ "$DURATION" =~ ^[0-9]+$ ]]; then
    DURATION="${DURATION}s"
fi

# ── 压测工具探测 ────────────────────────────────────────────────────────────
# 允许把本机自编译的压测工具（如 gcannon）放到 $WORK_DIR/bin。
[ -d "$WORK_DIR/bin" ] && export PATH="$WORK_DIR/bin:$PATH"

declare -A TOOL_OK=()
for tool in wrk gcannon h2load h2load-h3 zrk; do
    bin="$tool"
    if [ "$LOADGEN" = "docker" ]; then
        command -v docker >/dev/null 2>&1 || die "--loadgen docker 需要 docker"
        TOOL_OK["$tool"]=1
    elif command -v "$bin" >/dev/null 2>&1; then
        TOOL_OK["$tool"]=1
    else
        TOOL_OK["$tool"]=0
    fi
done

# 官方 driver 启动时会无条件执行 docker ps/prune；无 Docker 时用空桩避免报错噪声。
if [ "$LOADGEN" != "docker" ] && ! command -v docker >/dev/null 2>&1; then
    SHIM_DIR="$WORK_DIR/shim"
    mkdir -p "$SHIM_DIR"
    printf '#!/bin/sh\nexit 1\n' > "$SHIM_DIR/docker"
    chmod +x "$SHIM_DIR/docker"
    export PATH="$SHIM_DIR:$PATH"
fi

# ── 同步到仓库外工作区 ──────────────────────────────────────────────────────
ARENA_WORK="$WORK_DIR/arena"
HTTPLIB_WORK="$WORK_DIR/httplib"
ENTRY_WORK="$WORK_DIR/entry"
PID_FILE="$WORK_DIR/server.pid"
mkdir -p "$WORK_DIR"

cleanup() {
    local pid=""
    if [ -f "$PID_FILE" ]; then
        pid=$(cat "$PID_FILE" 2>/dev/null || true)
        if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
            kill "$pid" 2>/dev/null || true
        fi
        rm -f "$PID_FILE"
    fi
}
trap 'cleanup' ERR INT TERM

if [ "$SKIP_SYNC" != "1" ]; then
    info "同步 httplib -> $HTTPLIB_WORK"
    rsync -a --delete --exclude='/.git/' --exclude='/build*/' --exclude='/bin/' \
        --exclude='/install/' "$SRC_DIR/" "$HTTPLIB_WORK/"
    info "同步 HttpArena -> $ARENA_WORK"
    rsync -a --delete --exclude='/.git/' --exclude='/results/' \
        --exclude='/results-hosts/' --exclude='/site/static/logs/' \
        "$ARENA_DIR/" "$ARENA_WORK/"
fi
[ -f "$ARENA_WORK/scripts/benchmark.sh" ] || die "工作区 HttpArena 不完整: $ARENA_WORK"

# 复制入口并替换容器路径常量（只改工作区副本）。
mkdir -p "$ENTRY_WORK"
cp "$ARENA_WORK/frameworks/httplib/CMakeLists.txt" "$ARENA_WORK/frameworks/httplib/main.cxx" "$ENTRY_WORK/"
python3 - "$ENTRY_WORK/main.cxx" "$ARENA_WORK" <<'PY'
import pathlib, sys
p = pathlib.Path(sys.argv[1])
arena = pathlib.Path(sys.argv[2])
s = p.read_text()
repl = {
    '"/data/dataset.json"': f'"{arena / "data/dataset.json"}"',
    '"/data/static"': f'"{arena / "data/static"}"',
    '"/certs/server.crt"': f'"{arena / "certs/server.crt"}"',
    '"/certs/server.key"': f'"{arena / "certs/server.key"}"',
}
missing = [k for k in repl if k not in s]
if missing:
    raise SystemExit(f'入口路径常量已变化，无法替换: {missing}')
for k, v in repl.items():
    s = s.replace(k, v)
p.write_text(s)
PY

# ── profile 选择与工具校验 ──────────────────────────────────────────────────
tool_decl=$(declare -p TOOL_OK)
resolve_profiles() {
    (
        eval "$tool_decl"
        source "$ARENA_WORK/scripts/lib/common.sh"
        source "$ARENA_WORK/scripts/lib/profiles.sh"
        local -a requested=()
        if [ "$PROFILES_ARG" = "auto" ] || [ "$PROFILES_ARG" = "all" ]; then
            mapfile -t requested < <(python3 -c \
                'import json,sys; print("\n".join(json.load(open(sys.argv[1])).get("tests", [])))' \
                "$ARENA_WORK/frameworks/httplib/meta.json")
        else
            IFS=',' read -ra requested <<< "$PROFILES_ARG"
        fi
        local p tool
        for p in "${requested[@]}"; do
            [ -n "$p" ] || continue
            [ -n "${PROFILES[$p]+x}" ] || die "未知 profile: $p（可用: $(printf '%s ' "${!PROFILES[@]}")）"
            parse_profile "${PROFILES[$p]}"
            tool=$(endpoint_tool "$PROF_ENDPOINT")
            if [ "${TOOL_OK[$tool]:-0}" != "1" ]; then
                if [ "$PROFILES_ARG" = "auto" ]; then
                    echo "跳过 $p：缺少压测工具 $tool" >&2
                    continue
                fi
                die "profile $p 需要压测工具 $tool（本机不可用；--loadgen docker 或安装对应工具）"
            fi
            echo "$p"
        done
    )
}

if ! PROFILE_OUT=$(resolve_profiles); then
    exit 1
fi
mapfile -t SELECTED_PROFILES <<< "$PROFILE_OUT"
[ "${#SELECTED_PROFILES[@]}" -gt 0 ] || die "没有可运行的 profile；检查本机压测工具或 --profiles"
info "profiles: ${SELECTED_PROFILES[*]}"

# 工作区 meta.json 写入本轮选择的 tests：官方驱动的 zrk / h2load 前置构建
# 只针对选中的 profile 生效，避免误触发 docker build。
python3 - "$ARENA_WORK/frameworks/httplib/meta.json" "${SELECTED_PROFILES[@]}" <<'PY'
import json, pathlib, sys
p = pathlib.Path(sys.argv[1])
meta = json.loads(p.read_text())
meta['tests'] = sys.argv[2:]
p.write_text(json.dumps(meta, indent=2, ensure_ascii=False) + '\n')
PY

# ── 生成 hosts/local.sh（仅工作区，复用官方 driver 的其余全部逻辑） ─────────
mkdir -p "$ARENA_WORK/scripts/lib/hosts"
cat > "$ARENA_WORK/scripts/lib/hosts/local.sh" <<'LOCAL_HOST_EOF'
# 由 benchmark/run-local.sh 生成：以本机 server 进程替代官方 Docker 容器。
# 复用官方 framework_wait_ready()、endpoint_tool()、*_build_args|_run|_parse、
# meets_2xx_share()、save_result() 等全部实现。

framework_build() { :; }

_local_cpuset_clamp() {
    python3 - "$1" "$(nproc)" <<'PY'
import sys
spec, total = sys.argv[1], int(sys.argv[2])
cpus = set()
for part in spec.split(','):
    if '-' in part:
        a, b = part.split('-', 1)
        cpus.update(range(int(a), min(int(b), total - 1) + 1))
    elif 0 <= int(part) < total:
        cpus.add(int(part))
s = sorted(cpus)
if not s:
    print("")
else:
    out, start = [], s[0]
    prev = s[0]
    for c in s[1:]:
        if c != prev + 1:
            out.append(f"{start}" if start == prev else f"{start}-{prev}")
            start = c
        prev = c
    out.append(f"{start}" if start == prev else f"{start}-{prev}")
    print(",".join(out))
PY
}

# /proc/<pid>/stat 的 comm 可能含空格，先从最后一个 ')' 之后切分；
# 余下字段：$1=state ... $12=utime $13=stime $22=rss(pages)。
_local_stat_fields() {
    local pid="$1"
    sed 's/.*) //' "/proc/$pid/stat" 2>/dev/null \
        | awk -v ps="$(getconf PAGESIZE)" '{print $12, $13, $22 * ps / 1048576}'
}

framework_start() {
    local endpoint="$1" cpu_limit="${2:-}"
    framework_stop
    mkdir -p "$LOGS_DIR"
    local log="$LOGS_DIR/${FRAMEWORK}.${endpoint}.log"
    : > "$log"
    local cpus="${LOCAL_SERVER_CPUS:-}"
    if [ -z "$cpus" ] && [ -n "$cpu_limit" ]; then
        cpus=$(_local_cpuset_clamp "$cpu_limit")
    fi
    local -a prefix=()
    [ -n "$cpus" ] && prefix+=(taskset -c "$cpus")
    if [ "${LOCAL_SERVER_STRACE:-0}" = "1" ]; then
        prefix+=(strace -f -e trace=io_uring_setup,io_uring_enter,epoll_create1,epoll_ctl,epoll_wait
                 -o "$log.strace")
    fi
    "${prefix[@]}" "$LOCAL_SERVER_BIN" >"$log" 2>&1 &
    echo $! > "$LOCAL_SERVER_PID_FILE"
    LOCAL_SERVER_LOG="$log"
}

framework_stop() {
    local pid=""
    [ -f "$LOCAL_SERVER_PID_FILE" ] && pid=$(cat "$LOCAL_SERVER_PID_FILE" 2>/dev/null || true)
    if [ -n "$pid" ] && kill -0 "$pid" 2>/dev/null; then
        kill "$pid" 2>/dev/null || true
        for _ in $(seq 1 20); do kill -0 "$pid" 2>/dev/null || break; sleep 0.1; done
        kill -9 "$pid" 2>/dev/null || true
    fi
    rm -f "$LOCAL_SERVER_PID_FILE"
}

stats_start() {
    STATS_PID=""
    STATS_LOG=$(mktemp)
    local pid
    pid=$(cat "$LOCAL_SERVER_PID_FILE" 2>/dev/null || true)
    [ -n "${pid:-}" ] || return 0
    (
        while true; do
            _local_stat_fields "$pid" >> "$STATS_LOG" || break
            sleep 0.2
        done
    ) &
    STATS_PID=$!
}

stats_stop() {
    [ -n "${STATS_PID:-}" ] && kill "$STATS_PID" 2>/dev/null || true
    [ -n "${STATS_PID:-}" ] && wait "$STATS_PID" 2>/dev/null || true
    STATS_AVG_CPU="0%"
    STATS_PEAK_MEM="0MiB"
    STATS_BREAKDOWN=""
    if [ -n "${STATS_LOG:-}" ] && [ -s "$STATS_LOG" ]; then
        local avg peak
        # 与 docker stats 同口径：100% = 占满 1 个逻辑核（12 核最多约 1200%）。
        read -r avg peak < <(awk -v hz="$(getconf CLK_TCK)" '
            NR == 1 { start = $1 + $2 }
            {
                ticks = $1 + $2
                cpu = (ticks - start) / hz / (NR * 0.2) * 100
                if (cpu < 0) cpu = 0
                mem = $3
                if (mem > peak) peak = mem
            }
            END { printf "%.1f %.1f", cpu, peak }
        ' "$STATS_LOG")
        STATS_AVG_CPU="${avg}%"
        STATS_PEAK_MEM="${peak}MiB"
    fi
    [ -n "${STATS_LOG:-}" ] && rm -f "$STATS_LOG"
    STATS_PID=""
    STATS_LOG=""
}

cpu_acct_start() {
    CPU_ACCT_USEC=""
    _LOCAL_CPU_START=""
    local pid
    pid=$(cat "$LOCAL_SERVER_PID_FILE" 2>/dev/null || true)
    if [ -n "${pid:-}" ]; then
        read -r _u _s _ <<< "$(_local_stat_fields "$pid")" || true
        [ -n "${_u:-}" ] && _LOCAL_CPU_START=$((_u + _s))
    fi
}

cpu_acct_stop() {
    CPU_ACCT_USEC=""
    local pid ticks
    pid=$(cat "$LOCAL_SERVER_PID_FILE" 2>/dev/null || true)
    [ -n "${_LOCAL_CPU_START:-}" ] && [ -n "${pid:-}" ] || return 0
    read -r _u _s _ <<< "$(_local_stat_fields "$pid")" || true
    [ -n "${_u:-}" ] || return 0
    ticks=$((_u + _s))
    CPU_ACCT_USEC=$(( (ticks - _LOCAL_CPU_START) * 1000000 / $(getconf CLK_TCK) ))
    [ "$CPU_ACCT_USEC" -ge 0 ] 2>/dev/null || CPU_ACCT_USEC=""
}

dump_container_logs() {
    if [ -n "${LOCAL_SERVER_LOG:-}" ] && [ -f "$LOCAL_SERVER_LOG" ]; then
        tail -n "${FAIL_LOG_TAIL:-200}" "$LOCAL_SERVER_LOG" 2>/dev/null || true
    fi
}

dump_benchmark_logs() { dump_container_logs; }

save_benchmark_logs() {
    local profile="$1" conns="$2"
    local log_dir="${LOGS_DIR:-$ROOT_DIR/site/static/logs}/$profile/$conns"
    mkdir -p "$log_dir"
    if [ -n "${LOCAL_SERVER_LOG:-}" ] && [ -f "$LOCAL_SERVER_LOG" ]; then
        cp "$LOCAL_SERVER_LOG" "$log_dir/${FRAMEWORK}.log"
    else
        : > "$log_dir/${FRAMEWORK}.log"
    fi
}

GCANNON_CPUS="${LOCAL_LOAD_CPUS:-$GCANNON_CPUS}"
THREADS="${LOCAL_THREADS:-$THREADS}"
ASYNC_THREADS="$THREADS"
H2THREADS="$THREADS"
H3THREADS="$THREADS"
if [ -n "${LOCAL_DURATION:-}" ]; then
    for _p in "${SELECTED_PROFILES[@]}"; do PROFILE_DURATION["$_p"]="$LOCAL_DURATION"; done
fi
if [ -n "${LOCAL_WARMUP:-}" ]; then
    for _p in "${SELECTED_PROFILES[@]}"; do PROFILE_WARMUP["$_p"]="$LOCAL_WARMUP"; done
fi
LOCAL_HOST_EOF
{
    printf 'SELECTED_PROFILES=('
    printf ' %q' "${SELECTED_PROFILES[@]}"
    printf ')\n'
} >> "$ARENA_WORK/scripts/lib/hosts/local.sh"

# ── 逐变体构建并调用官方 driver ─────────────────────────────────────────────
mapfile -t VARIANT_LIST <<< "$(echo "$VARIANTS" | tr ',' '\n' | sed '/^$/d')"
[ "${#VARIANT_LIST[@]}" -gt 0 ] || die "--variants 不能为空"
for v in "${VARIANT_LIST[@]}"; do
    [ -n "${VARIANT_ARGS[$v]+x}" ] || die "未定义变体: $v（用 --variant '$v=<cmake args>' 定义）"
done

GEN="Unix Makefiles"
command -v ninja >/dev/null 2>&1 && GEN="Ninja"

TS="$(date +%Y%m%d-%H%M%S)"
SUMMARY_DIR="$WORK_DIR/results/$TS"
mkdir -p "$SUMMARY_DIR"

for variant in "${VARIANT_LIST[@]}"; do
    info "===== variant: $variant ====="
    read -ra vargs <<< "${VARIANT_ARGS[$variant]}"
    read -ra eargs <<< "$EXTRA_CMAKE_ARGS"
    BDIR="$WORK_DIR/build-$variant"
    if [ "$SKIP_BUILD" != "1" ]; then
        cmake -S "$ENTRY_WORK" -B "$BDIR" -G "$GEN" \
            -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_C_COMPILER="$CC" -DCMAKE_CXX_COMPILER="$CXX" \
            -DCMAKE_INTERPROCEDURAL_OPTIMIZATION=ON \
            -DCMAKE_C_FLAGS="-march=native -mtune=native" \
            -DCMAKE_CXX_FLAGS="-march=native -mtune=native" \
            -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" \
            -DHTTPLIB_SOURCE_DIR="$HTTPLIB_WORK" \
            "${eargs[@]}" "${vargs[@]}"
        cmake --build "$BDIR" -j"$CORES" --target server
    fi
    [ -x "$BDIR/server" ] || die "找不到编译产物 $BDIR/server（SKIP_BUILD=1 时需先编译）"

    # 每个变体独立归档官方 JSON，避免被下一变体覆盖。
    VAR_RESULT_DIR="$SUMMARY_DIR/$variant"
    mkdir -p "$VAR_RESULT_DIR"

    export HOST_PROFILE=local
    export SKIP_TUNE=true
    export LOCAL_SERVER_BIN="$BDIR/server"
    export LOCAL_SERVER_PID_FILE="$PID_FILE"
    export LOCAL_SERVER_CPUS="$SERVER_CPUS"
    export LOCAL_LOAD_CPUS="$LOAD_CPUS"
    export LOCAL_THREADS="$THREADS"
    export LOCAL_DURATION="$DURATION"
    [ -n "$DURATION" ] && export DURATION
    export LOCAL_WARMUP="$WARMUP"
    export LOCAL_SERVER_STRACE="$STRACE"
    export LOADGEN_DOCKER="false"
    [ "$LOADGEN" = "docker" ] && export LOADGEN_DOCKER=true
    export RUNS COOLDOWN_TEST COOLDOWN_RUN

    info "运行官方 driver: $variant x ${#SELECTED_PROFILES[@]} profiles"
    bash "$ARENA_WORK/scripts/benchmark.sh" httplib "$(IFS=,; echo "${SELECTED_PROFILES[*]}")" --save

    # 拷贝该变体的官方结果 JSON，并按 profile/conns 汇总。
    python3 - "$ARENA_WORK/results-hosts/local" "$VAR_RESULT_DIR" "$variant" <<'PY'
import json, pathlib, shutil, sys
src_root, dst_root, variant = map(pathlib.Path, sys.argv[1:4])
for j in sorted(src_root.glob('*/*/*.json')):
    rel = j.relative_to(src_root)
    dst = dst_root / rel
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(j, dst)
PY
done

# ── 汇总对照表 ──────────────────────────────────────────────────────────────
info "汇总结果: $SUMMARY_DIR"
python3 - "$SUMMARY_DIR" "${VARIANT_LIST[@]}" <<'PY'
import json, pathlib, sys
root, variants = pathlib.Path(sys.argv[1]), sys.argv[2:]
rows = {}
for v in variants:
    for j in sorted((root / v).glob('*/*/*.json')):
        try:
            d = json.loads(j.read_text())
        except Exception:
            continue
        key = (j.parent.parent.name, d.get('connections'))
        cpr = d.get('cpu_per_req_us')
        if not isinstance(cpr, (int, float)):
            # 官方仅对固定速率 profile 写 cpu_per_req_us；其余从 cpu% 与时长折算。
            cpu = float(str(d.get('cpu', '0')).rstrip('%'))
            dur = float(str(d.get('duration', '0')).rstrip('s'))
            rps = d.get('rps', 0)
            cpr = cpu / 100 * dur * 1e6 / rps if rps and dur else None
        rows.setdefault(key, {})[v] = (
            d.get('rps', 0), d.get('avg_latency', ''), d.get('p99_latency', ''),
            f'{cpr:.3f}' if isinstance(cpr, (int, float)) else '-',
        )
header = ['profile/conns'] + [f'{v}: rps / avg / p99 / cpu_us' for v in variants]
print('\n' + ' | '.join(header))
print('-' * (len(' | '.join(header)) + 10))
tsv = root / 'summary.tsv'
with tsv.open('w', encoding='utf-8') as f:
    f.write('\t'.join(header) + '\n')
    for (profile, conns), by_v in sorted(rows.items()):
        cells = [f'{profile}/{conns}']
        for v in variants:
            rps, avg, p99, cpr = by_v.get(v, (0, '', '', '-'))
            cells.append(f'{rps} / {avg} / {p99} / {cpr}')
        print(' | '.join(cells))
        f.write('\t'.join(cells) + '\n')
print(f'TSV: {tsv}')
PY
cleanup
