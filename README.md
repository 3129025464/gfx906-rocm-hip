![gfx906 HIP / ROCm · 同一套 ROCclr 源码，Linux 走 ROCr / HSA 生成 SO，Windows 走 PAL 792 生成 DLL](docs/assets/runtime.svg)

<p align="center">
  <a href="LINUX.md"><strong>Linux</strong></a> &nbsp;·&nbsp;
  <a href="WINDOWS.md"><strong>Windows</strong></a> &nbsp;·&nbsp;
  <a href="LINUX.md#无模型验卡">验卡</a> &nbsp;·&nbsp;
  <a href="VALIDATION.md">实测</a> &nbsp;·&nbsp;
  <a href="https://github.com/3129025464/gfx906-strata-wave64">引擎 ↗</a>
</p>

**一套 HIP / ROCclr 源码，两个原生后端。** 为 AMD Vega 20（`gfx906`）构建 Linux `.so` 和 Windows `.dll`，保留真实的设备架构。可以不装 Strata、不下载模型，单独验证运行库和双卡传输。

Independent HIP 7.17 / ROCm 10.2 source port for AMD Vega 20. Not an AMD distribution.

## 🧩 选择平台

| 平台 | 调用路径 | 已验证的范围 |
| --- | --- | --- |
| [Linux](LINUX.md) | ROCclr → ROCr / HSA → KFD / amdgpu | 两张 Radeon Pro VII 实机通过 HIP、数学库、GemmEx、双向 PCIe 显存读写和主机中转。 |
| [Windows](WINDOWS.md) | ROCclr → PAL 792 → WDDM | 已构建并加载 DLL，HIPRTC 离线编译得到 gfx906 Wave64 对象。测试机是 gfx1150，**尚未验证 Windows gfx906 实卡执行**。 |

如果只想用已配齐运行库的 [Strata Wave64 本地组件](https://github.com/3129025464/gfx906-strata-wave64)，无需再安装一套 HIP。这里提供的是运行库适配源码和工具，不是显卡驱动、完整 SDK 或预编译镜像。

## 📊 数学库配置对照

同一对显卡、同一组 12 项数学测试。只有 gfx908 数据时通过 2 项；换成 gfx906 数学主库和设备数据后通过 8 项；再启用 KPACK，随机数和求解器也通过了。

<picture>
  <source media="(max-width: 620px)" srcset="docs/assets/math-compact.svg">
  <img src="docs/assets/math.svg" alt="Linux 双卡数学测试：只有 gfx908 数据通过 2/12，gfx906 关闭 KPACK 通过 8/12，gfx906 开启 KPACK 通过 12/12。">
</picture>

**编译器和设备内核要分开看。** Linux 构建使用文件名带 `gfx908` 的 SDK 提供工具链和公共依赖，但探针按 `--offload-arch=gfx906` 编译，数学数据来自 gfx906 包。无需设置 `HSA_OVERRIDE_GFX_VERSION`。

## 🧪 双卡验收

在 Ubuntu 24.04 系列环境从源码重建后，使用两张 16 GiB Radeon Pro VII 测试。以下只代表这台 Linux 主机。[完整判据与产物摘要](VALIDATION.md)

| 测试 | 结果 | 验证内容 |
| --- | ---: | --- |
| [HIP](probes/runtime-probe.hip) | **28/28** | 流、事件、图、内存、HIPRTC、协作启动与并发等 |
| [数学库](probes/math-probe.hip) | **12/12** | hipBLAS、rocBLAS、FP16、FFT、随机数和求解器 |
| [GemmEx](probes/gemmex.hip) | **8/8** | FP16 / BF16 输入、FP32 累加，含非对齐尺寸与输出保护 |
| [P2P 直访](probes/linux-peer.hip) | **双向通过** | 对端显存读写零错误，另有 4/4 跨卡拷贝通过 |
| [主机中转](probes/staged-transfer.hip) | **6/6** | 禁用直访后，两个方向各验证三种传输长度 |

`HIP_AND_MATH=40/40` 是前两项之和，GemmEx 另计。普通拷贝成功不能证明硬件支持 P2P。先按 [Linux 指南](LINUX.md) 构建，再在空闲显卡上分别运行 `check --peer` 和 `check --staged`，核对输出与退出码。

## 🛠️ 适配源码

- **共用层**：[5 组补丁](patches)和 [9 个新增文件](overlay)覆盖 HIP API、内存、流、图、HIPRTC 和程序加载。[源码锁](runtime/provenance/source-lock.json)记录上游来源。
- **双卡与后端**：[Linux ROCr 适配](patches/02-linux-rocr.patch)按方向检查设备访问权限；[Windows PAL 适配](runtime/port/pal792-official)依赖匹配的驱动接口，两者不共用二进制。
- **数学依赖**：从 AMD `10.2.0a20261022` 预发布包选择 7 个数学库、210 个 rocBLAS 数据和内核文件、4 个 KPACK，[逐项核验摘要](linux/math-files.sha256)。不是从头重编全部 ROCm 数学库。[Windows 数学工具](WINDOWS.md#数学库工具)单独提供。

[发布说明](RELEASE.md) · [MIT 许可](LICENSE) · [第三方声明](NOTICE) · [上游许可](licenses)
