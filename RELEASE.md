**gfx906 HIP 7.17 / ROCm 10.2**

- 开源 HIP / ROCclr 共用补丁、Linux ROCr/HSA 传输适配、Windows PAL 792 后端和数学库适配工具。
- Linux 从源码重新编译，双 Radeon Pro VII：HIP 与数学库 40/40，GemmEx 8/8，PCIe 双向远端读写、四组拷贝和六组主机中转通过。
- Windows 已完成 DLL 构建、加载和 HIPRTC 离线编译，尚未在 Windows gfx906 实卡上验证。
- Linux 数学组件包含 AMD `10.2.0a20261022` 预发布包。
- 仅发布适配源码，不含专有组件、SDK、镜像、模型或显卡固件。非 AMD 官方发行版。

[Linux 构建](LINUX.md) · [Windows 构建](WINDOWS.md) · [实测记录](VALIDATION.md) · [配套引擎](https://github.com/3129025464/gfx906-strata-wave64)
