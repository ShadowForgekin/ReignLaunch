# ReignLaunch

轻量级 Minecraft 启动器 · C++17 + FLTK

> 官网：https://reignlaunch.gicp.fun

## 平台支持

| 平台 | 状态 | 说明 |
|---|---|---|
| **Windows 10 / 11 (x64)** | ✅ **完全支持** | 推荐使用 |
| Windows 7 / 8 / 8.1 | ❌ 不支持 | 启动时会提示并自动退出 |
| Linux | ⏳ 计划中 | 界面层依赖 Win32 API，需移植 |
| macOS | ⏳ 计划中 | 同上 |

> **注意**：在非 Windows 系统上构建会触发编译期错误提示，这是有意为之。
> 运行期也会做二次检测，不满足条件会弹窗提示后自动退出。

## 特性

- 多账户（离线 / 第三方皮肤站 / 微软登录）
- 版本管理 · 加载器自动安装（Fabric / Quilt / Forge / NeoForge）
- 模组下载（Modrinth / CurseForge 双源搜索，可选下载目录）
- 内置下载器（libcurl + HTTP/2，BMCLAPI 镜像加速）
- 自定义标题栏 · 下载进度浮窗 · 实时速度
- 深色 UI · 中文优化

## 下载

从 [Releases](https://github.com/ShadowForgekin/ReignLaunch/releases) 下载 `ReignLaunch.exe`，无需安装。

## 官网

官网源码位于 [website/](website/) 目录，可直接部署到任意静态托管：
https://reignlaunch.gicp.fun

## 构建

```
cd src
build.bat
```

**依赖**：
- MinGW-w64 GCC 16.2+（x86_64）
- FLTK 1.4.5（`libfltk.a`）
- libcurl 8.23（`third_party/curl`）
- miniz 3.1.2 · nlohmann/json 3.12.0

## 版本

**v1.0.0 正式版**（2026-12-20）— 首个正式版本

## 制作人

加纳GanarilMyrth（抖音）

## 许可

MIT License