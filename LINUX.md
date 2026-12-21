# Linux x86-64 · 构建与验卡

[返回首页](README.md) · [Linux 构建](#linux-构建) · [打包运行时](#构建-docker-运行时) · [双卡测试](#无模型验卡) · [离线缓存](#离线重建和版本锁) · [验收记录](VALIDATION.md)

此流程用于重建 HIP 运行库并独立验卡。仅使用已配齐运行库的 Strata 本地组件时，无需重复构建。Windows 使用单独的 [PAL 构建步骤](WINDOWS.md)。

## Linux 构建

下面以 Ubuntu 24.04 x86-64 为例。建议在干净的开发环境里执行，使用短、无空格路径。构建需要 Python 3.11+、Git、CMake 3.27+ 和 C++ 工具链。运行时另需兼容的宿主机 amdgpu、KFD 及 render 节点权限。下载前请查看 [上游版本](runtime/provenance/source-lock.json)、[SDK 与数学包来源](runtime/provenance/linux-inputs.json)及对应条款。

```bash
sudo apt-get install -y git build-essential cmake ninja-build pkg-config python3-venv \
  libdrm-dev libelf-dev libgl-dev libglx-dev libnuma-dev libopengl-dev \
  libpciaccess-dev libzstd-dev zlib1g-dev

git clone https://github.com/3129025464/gfx906-rocm-hip.git
cd gfx906-rocm-hip
python3 -m venv .venv
source .venv/bin/activate
python3 -m pip install --require-hashes -r linux/requirements.txt

# 只下载构建 Linux 所需的上游源码，应用补丁并验证还原后的文件树。
python3 tools/prepare.py sources
python3 tools/prepare.py verify

# 已有相同 SDK 可跳过以下三行，将 ROCM_PATH 指向该 SDK。
python3 tools/prepare.py linux-sdk
mkdir sdk
tar -xzf cache/therock-dist-linux-gfx908-10.2.0.tar.gz -C sdk
export ROCM_PATH="$PWD/sdk"

python3 tools/prepare.py linux-math
python3 build.py --target linux --rocm-prefix "$ROCM_PATH" --check
JOBS=8 bash linux/build.sh
```

**为什么 SDK 文件名是 `gfx908`？** 它提供该版编译器、公共头文件、ROCr 和 COMGR 等依赖。探针按 `--offload-arch=gfx906` 编译，数学数据单独取自 `gfx906` 包，不使用 `gfx908` 内核替代。不要设置 `HSA_OVERRIDE_GFX_VERSION`。

产物位于 `build/hip/replacement-kit/lib/`，包含 `libamdhip64.so.7`、`libhiprtc.so.7` 和 `libhiprtc-builtins.so.7`。相邻的 `replacement-manifest.json` 记录摘要和导出检查。只需要 HIP 库时可以不执行 `linux-math`，但以下容器测试和引擎运行需要配套数学包。

## 构建 Docker 运行时

`linux/stage.py` 只从清单中选取依赖，校验新的 HIP 产物，加入 bitcode、探针和许可证。它不会把工作目录、模型或宿主机配置一起打包。**只用 `context/` 作为 Docker 构建上下文**。

```bash
python3 linux/stage.py
base=ubuntu:24.04       # 或使用已备好的兼容 Ubuntu 24.04 基础镜像
image=gfx906/rocm-hip:10.2.0-hip7.17-release
docker image inspect "$base" >/dev/null || docker pull "$base"
docker build --network=none --pull=false --build-arg BASE="$base" -t "$image" context
```

这里的 `gfx906/rocm-hip` 是本地构建标签，不是公共镜像地址。镜像默认以 UID 1000 运行，构建过程中以这个身份检查 `SHA256SUMS`。构建成功后，它可直接作为[引擎 Dockerfile](https://github.com/3129025464/gfx906-strata-wave64/blob/main/Dockerfile) 的 `RUNTIME`。

## 无模型验卡

先检查 `ls -l /dev/kfd /dev/dri/renderD*`，按实际情况选择节点。测试前请先腾出显存。下面示例使用 Bash，不需要 `--privileged`、宿主网络或挂载用户目录。

```bash
image=gfx906/rocm-hip:10.2.0-hip7.17-release
nodes=(/dev/kfd /dev/dri/renderD128 /dev/dri/renderD129)  # 单卡删掉第二个 render 节点
opts=(--rm --pull=never --network=none --ulimit core=0)
for node in "${nodes[@]}"; do
  opts+=(--device="$node" --group-add "$(stat -c %g "$node")")
done
check() { docker run "${opts[@]}" "$image" /opt/gfx906/validation/accept.sh "$@"; }
check 0 1      # 单卡改为 check 0；卡号按容器内可见顺序
# 以下两项只用于恰好两张可见卡：
check --peer   # 返回 0 才表示双向远端显存读写通过；2 表示条件不足或不可用
check --staged # 独立验证经锁页主机内存中转，无需 P2P
```

成功的双卡矩阵输出 `HIP_AND_MATH=40/40` 和 `GEMMEX=8/8`。请同时检查退出码。`--peer` 另需看到 `result=bidirectional_peer_read_write_pass`。如果不支持直访，请按实际硬件结果使用中转，不要仅凭架构名称宣称支持。

## 离线重建和版本锁

`tools/prepare.py` 默认把上游文件缓存在 `cache/`。所有下载动作都可添加 `--cache /path/to/cache --offline`，此时缺少文件或摘要不符会报错，不会换到其他版本。SDK 归档约 2.32 GB，两个 Linux wheel 合计约 702 MiB。预发布包可能下架，请在符合上游条款的前提下保留本地缓存。

`runtime/port/src/` 是生成目录。`sources`、`linux-math`、`windows-deps`、`windows-sdk` 和打包脚本不覆盖已存在的输出。要修改补丁，请在新目录重建并核对差异，不要丢弃自己的修改。`verify` 检查未编译的还原树；编译器在源码树生成的文件也会影响结果。
