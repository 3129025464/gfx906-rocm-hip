# 验证记录 · HIP 7.17 / ROCm 10.2

## Linux：从公开源码重建

使用 Linux x86-64、Ubuntu 24.04 系列构建环境、GCC 13、CMake 3.28，两张 16 GiB Radeon Pro VII。两张卡均报告 `gfx906:sramecc+:xnack-`、`wave=64`、HIP 版本号 `71726434`。运行时容器采用本地 Ubuntu 24.04.5 基础镜像、UID 1000、禁用网络，仅传入 KFD 和两个 render 节点。没有使用设备身份覆盖。

1. 从固定版本的 5 个 AMD 源码归档还原 Linux 树，应用补丁和新增文件后，**2156 个文件的路径和内容**与用于移植的源码一致。Windows 互操作目录不参与 Linux 构建。校验方法是按路径排序，逐文件生成 `SHA256 + 两个空格 + 相对路径 + LF`，再对整体取 SHA-256，见[两棵树的摘要](runtime/provenance/patched-trees.json)。
2. 使用干净构建目录重新编译 HIP、HIPRTC、builtins 和 5 个探针。Release、HSA 开启、PAL 关闭、KPACK 开启。`libamdhip64.so` 导出 592 条，SDK 参考的 569 条均存在。符号存在不等于语义完全兼容。
3. 核对两个 Linux wheel 的整包 SHA-256、wheel 内 RECORD 和 [221 条文件摘要](linux/math-files.sha256)，再核对 [17 项 SDK 运行依赖](linux/sdk-libs.sha256)。Docker 打包时非 root 用户读回 418 个文件做完整性检查。部署镜像和本次重编的验证镜像分开，不以旧镜像里的结果代替新编译的测试。
4. 在重建的镜像中运行下面三组[验收命令](linux/accept.sh)，进程均以状态 0 退出。矩阵动态核对两张卡的 PCI 标识，确认 HIP 来自 `/opt/gfx906/lib/libamdhip64.so.7`。

| 验收项 | 结果 | 判据 |
| --- | ---: | --- |
| [HIP](probes/runtime-probe.hip) | 28/28 | 每卡 14 项，包含计算、流、事件、图、注册/映射主机内存、二维拷贝、原子、纹理、托管内存、内存池、HIPRTC、两种协作启动和并发压力 |
| [数学库](probes/math-probe.hip) | 12/12 | 每卡执行 hipBLAS、rocBLAS、FP16、FFT、随机数及求解器 |
| [GemmEx](probes/gemmex.hip) | 8/8 | 2 卡 × FP16/BF16 输入 × 2 个形状，FP32 累加，含非对齐尺寸、转置和输出保护区检查 |
| [PCIe 直访](probes/linux-peer.hip) | 双向通过 | 两个方向的 capability 和 attr 均为 1，HSA 链路均为 `pcie`。对启用前后分配的缓冲区验证跨卡读写，每种 2097113 个 32 位字，零错误 |
| 跨卡拷贝 | 4/4 | 两个传输方向 × 两个队列，每次 8388452 字节，零错误 |
| [主机中转](probes/staged-transfer.hip) | 6/6 | 两个方向各验证 2564、131084、8388452 字节，不启用 peer，零错误 |

`HIP_AND_MATH=40/40` 是前两行之和，不含单列的 `GEMMEX=8/8`。`--peer` 和 `--staged` 与基础矩阵独立。该机器开启 Above 4G Decoding 并重启后，双向直访才通过。**不能据此认定所有主板、驱动和 gfx906 组合都能直访**。运行库不会更改 BIOS、驱动参数或主机安全设置。

### 为什么必须配对数学库

前期同一双卡对照中，只有 gfx908 数学数据时，12 项数学测试仅通过 2 项。换成匹配的 gfx906 数据和数学主库后，未启用 KPACK 的旧自编版通过 8/12，失败项是两卡 RNG 和求解器。开启 KPACK 后通过 12/12。这是当前依赖组合的结果，不表示所有数学库或所有算子已验证。

### 本次冷构建产物标识

```text
0f97f9d4f344462141a32126d1e80e6d61fcc7e32193beed2cf5cabe091c04f9  libamdhip64.so.7
173420ed8d456bdbe8ba6346d619c7f2c95654f1a49140cec1d9c1d1d8f50333  libhiprtc-builtins.so.7
9e89e7e23a28155c414fa8a514dff80273547e4e823a4335bbbf259248b0e753  libhiprtc.so.7
```

这些是本次验证产物的 SHA-256，不作为其他构建的硬性门槛。HIP 和 HIPRTC 的整文件摘要与先前部署构建不同；不声称二进制逐字节复现。上述结果来自这次重建，不包含新一轮整模吞吐测试。[引擎的整模基准](https://github.com/3129025464/gfx906-strata-wave64/blob/main/VALIDATION.md)单独记录。

## Windows：源码还原与后续 DLL 验证

### 第一轮：构建准备

- 使用 6 份上游源码归档（含本地提供的互操作输入），还原 2430 个文件。文件树 SHA-256 与目标源码一致。核对 zlib 1.3.2、zstd 1.5.7、Vulkan-Headers 1.4.328、WKMI 四项输入。
- [PrepareBatchSources.py](runtime/port/pal792-official/PrepareBatchSources.py) 的固定输入检查通过，成功生成 `commandqueue.cpp`、`OnlineModules.cpp` 和 `RawResourceOperations.inl`。
- `build.py --target windows --check` 检测到缺少匹配的 ROCm 10.2 Windows SDK，未继续编译或运行 DLL。没有在 Windows 上重测数学工具、P2P、完整 HIP 一致性或模型性能。

### 配齐 SDK 后：Release 构建、加载与离线编译

- 使用同一套适配源码、PAL 792 和 KPACK 构建了 `amdhip64_7.dll`、`hiprtc0717.dll` 和 `hiprtc-builtins0717.dll`。`amd_comgr0717.dll` 与 `rocm_kpack.dll` 来自配套 SDK，不计入重编译产物。
- 在独立目录中校验并加载上述 5 个 DLL。HIP 导出 727 项，包含参考 SDK 的 722 项；HIPRTC 导出 142 项，builtins 导出 2 项。导出覆盖不等于 API 语义全部通过。
- HIPRTC 离线编译输出 `EF_AMDGPU_MACH_AMDGCN_GFX906`，元数据 `wavefront_size=64`。测试工作站实际 GPU 是 `gfx1150`，**未在 Windows 的 gfx906 实卡上执行内核**。未验证该环境下的计算精度、双卡直访和模型吞吐。构建与隔离加载说明见 [Windows 指南](WINDOWS.md)。

本项目不包含完整 ROCm 一致性测试、长期压力验证或不同驱动组合的兼容性认证。外部组件请按各自许可证获取。
