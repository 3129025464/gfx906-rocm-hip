# Windows x64 · PAL 792 后端

Windows 与 Linux 共用 HIP / ROCclr 源码，但不是同一个二进制。Windows 的[后端实现](runtime/port/pal792-official)与[底层适配](runtime/port/pal792)被编入 HIP DLL。目录名 `pal792-official` 是原工程内部名称，不表示 AMD 认证。实现使用与驱动版本有关的 PAL 私有接口；不能把 Linux 的 P2P、协作启动或数学库结果套用到 Windows。

## 构建步骤

使用短路径的独立 checkout，例如 `C:\src\gfx906-rocm-hip`。需要 Python 3.11+、Git、Visual Studio 的 C++ x64 工具、Windows SDK、MSVC、CMake 和 Ninja。使用 [固定 SDK 和依赖版本](runtime/provenance/windows-inputs.json)，不要混用系统里的旧 HIP DLL。

1. 阅读 [AMD 上游源码清单](runtime/provenance/source-lock.json)。自行从清单内 `shared/amdgpu-windows-interop` 对应的发布地址取得 `amdgpu-windows-interop.tar.gz`，核对使用条款后放入 `cache/`。这个独立授权的归档不会随仓库发布。Windows 需要该输入，默认 Linux 构建不下载它。
2. 在仓库根目录用 PowerShell 执行以下命令。`windows-deps` 下载固定版本的 zlib、zstd、Vulkan-Headers 和 AMD WKMI 库；`windows-sdk` 下载 Core、Libraries、Devel 三个 wheel 并在项目目录生成开发环境。已有同版完整 SDK 时可以跳过 `windows-sdk`，用 `--sdk` 指向现有目录。

```powershell
python tools/prepare.py sources --interop cache/amdgpu-windows-interop.tar.gz
python tools/prepare.py verify
python tools/prepare.py windows-deps
python tools/prepare.py windows-sdk
python build.py --target windows --sdk .\sdk --check
python build.py --target windows --sdk .\sdk --jobs 8
```

若需要指定 Visual Studio，传入 `--vs` 安装根目录。离线构建使用 `--offline --cache <目录>`，参数传给 `tools/prepare.py` 的相应子命令。不要把 Windows 数据覆写到已生成的 Linux 源码树，建议每个平台使用单独的工作目录。

成功后查看 `build/unified/windows/replacement-kit/bin/`。构建程序核对 HIP、HIPRTC 和 builtins 的 DLL 导出，核验对应的 COMGR 与 KPACK 文件。把配套运行库放入独立测试目录，先确认应用实际加载的路径；不要覆盖系统驱动目录。

## 数学库工具

| 工具 | 用途 |
| --- | --- |
| [extract_tensile_102.py](tools/extract_tensile_102.py) | 从指定的 Windows gfx906 设备包提取 rocBLAS Tensile 设备对象。`python tools/prepare.py windows-device` 只下载并核验 wheel。 |
| [hipblaslt_gfx906.py](tools/packaging/hipblaslt_gfx906.py) | 在固定的 [rocm-libraries 源码](https://github.com/ROCm/rocm-libraries/tree/8faffed0f978198ccf6fcfbd57e8db6afc83f35f/projects/hipblaslt) 上使用 TensileLite，另含 BF16、分组与 INT8 补丁；需自备该版本的生成器依赖。 |
| [miopen_gfx906.py](tools/packaging/miopen_gfx906.py) | 准备 MIOpen 数据库。ECC 关闭的本地 FindDB 仅记录 60 CU 设备的一项配置，并非完整算子覆盖。 |
| [verify_amd_kpacks.py](tools/packaging/verify_amd_kpacks.py) | 检查已准备好的 Windows 数学库中 KPACK 的注册和载入情况，不替代数值验算。 |

每个工具支持 `--help`。这些工具不属于 Linux 构建流程，运行 `build.py` 也不会自动构建整套数学库。已完成 Windows DLL 构建、隔离加载和面向 gfx906 的 HIPRTC 离线编译；Windows gfx906 实机执行尚未验证。见[验收记录](VALIDATION.md)。
