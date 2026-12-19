**gfx906 HIP 7.17 / ROCm 10.2 · Source R1**

- 开源 HIP / ROCclr 共用补丁、Linux ROCr/HSA 传输适配、Windows PAL 792 后端和数学库适配工具。
- Linux 从源码重新编译，双 Radeon Pro VII：HIP 与数学库 40/40，GemmEx 8/8，PCIe 双向远端读写、四组拷贝和六组主机中转通过。
- Windows 已校验源码还原及构建前的源码生成；未在匹配 SDK 上编译和实测 DLL。Linux 数学组件包含 AMD `10.2.0a20261022` 预发布包。
- 仅发布适配源码，不含专有组件、SDK、镜像、模型或显卡固件。非 AMD 官方发行版。

[构建说明](https://github.com/3129025464/gfx906-rocm-hip#readme) · [实测记录](https://github.com/3129025464/gfx906-rocm-hip/blob/main/VALIDATION.md) · [配套引擎](https://github.com/3129025464/gfx906-strata-wave64)
