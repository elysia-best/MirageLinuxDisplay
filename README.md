<div align="center">

# MirageLinuxDisplay

MirageWallpaper 的 Linux 桌面显示集成层

[文档](https://elysia-best.github.io/MirageLinuxDisplay/) ·
[快速开始](#快速开始) ·
[架构说明](docs/ARCHITECTURE.md) ·
[协议文档](docs/protocol.md) ·
[Issue](https://github.com/elysia-best/MirageLinuxDisplay/issues/new/choose)

</div>

## 简介

MirageLinuxDisplay 定义了基于 `AF_UNIX` 域套接字（`unix-seqpacket`）的 `mirage-display-v1` 协议，提供 C ABI 的消费端、生产端、路由核心（broker）和 EGL/Vulkan DMA-BUF 导入导出工具。渲染端把帧以 DMA-BUF 和显式同步交给桌面环境适配器显示，适配器再把指针事件和窗口遮挡状态回传给渲染端。

当前版本：

- **库版本**：`0.3.0`（内部 C++20 实现，`include/` 仅导出 C11/C++ 通用 C ABI）
- **协议版本**：`mirage-display-v1.4`（以 [`protocol/mirage_display_v1.xml`](protocol/mirage_display_v1.xml) 为准）

> **0.3.0 升级提示**：`WINDOW_STATE` 扩展为 `{ flags, coverage_percent }`，协议小版本升至 `v1.4`。broker 不兼容旧小版本，升级后需要同时更新 MirageQt 和桌面端插件。

## 架构概览

```text
渲染端 (Scene / Web / Video)
         |  DMA-BUF + 显式同步
         v
   broker (嵌入在 MirageQt 中)
         |  $XDG_RUNTIME_DIR/mirage-wallpaper/display-v1.sock
         v
   libmirage_display
    /       |        \
  KDE    GNOME    layer-shell
```

- **broker**（[`include/mirage_display_broker.h`](include/mirage_display_broker.h)）：监听 `0600` 权限的 Unix socket，用 `SO_PEERCRED` 校验同 UID 对端，按稳定输出 ID 路由生产者和消费者。只转发协议消息和 FD，不做像素拷贝；生产者需确认消费者所在的 DRM render node 后才能提交缓冲池。
- **核心库**（[`include/mirage_display.h`](include/mirage_display.h)、[`include/mirage_display_producer.h`](include/mirage_display_producer.h)）：非阻塞握手、缓冲池代际管理、显式同步、指针事件和窗口状态上报。
- **GPU 工具**（[`gpu/`](gpu/)）：EGL（`EGL_EXT_image_dma_buf_import`）和 Vulkan（external memory FD / DRM modifier）导入，支持 syncobj 扇出与释放。

## 适配器状态

| 适配器 | 会话 | 状态 | 说明 |
| --- | --- | --- | --- |
| [KDE Plasma 6](adapters/kde/README.md) | X11 / Wayland | ✅ 已实现 | Qt Quick 显示项 + 自包含壁纸包，支持 OpenGL/EGL 与 Vulkan 双后端、多屏、缩放旋转、指针转发和窗口状态检测 |
| GNOME Shell | X11 / Wayland | 规划中 | 仓库内尚无实现 |
| [layer-shell](adapters/wayland/README.md) | Wayland | ✅ 已实现 | 独立 `mirage-wayland-layer-shell` CLI，面向 wlroots / Hyprland / Niri，EGL/GLES2 背景层显示与可选指针位置回传 |

## 本项目不负责的部分

- **不管理裸 X11 根窗口**：X11 和 Wayland 都走桌面环境自身的壁纸表面接口。
- **不包含壁纸业务控制**：暂停、音量、帧率、用户属性等控制仍走 MirageQt 与渲染器之间的 JSON 标准输入通道，不在 `mirage-display-v1` 协议范围内。

## 快速开始

### 构建核心库与测试

在仓库根目录执行：

```sh
cmake -S . -B build -G Ninja -DMIRAGE_DISPLAY_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

检测到对应开发库时会自动启用 Vulkan 和 EGL 工具，也可通过 `-DMIRAGE_DISPLAY_WITH_VULKAN=OFF` 或 `-DMIRAGE_DISPLAY_WITH_EGL=OFF` 手动关闭。

### 构建 KDE Plasma 6 壁纸包

依赖：CMake >= 3.20、Ninja、Qt 6.5+（Gui、Qml、Quick）、pkg-config、EGL/GLESv2 开发包。

```sh
cmake -S . -B build-kde-package -G Ninja \
  -DMIRAGE_DISPLAY_PLUGIN_QML=ON \
  -DMIRAGE_DISPLAY_WITH_EGL=ON \
  -DMIRAGE_DISPLAY_QML_URI=Mirage.DisplayEmbed
cmake --build build-kde-package --target mirage-wallpaper-package
```

产物为自包含壁纸包 `build-kde-package/adapters/kde/mirage-wallpaper-0.3.0.zip`（内置原生 QML 模块）。修改协议或 C++ 代码后重新执行 `cmake --build` 即可重编并重新打包。

> 根目录 CPack 生成的 `mirage-linux-display-<version>-Linux.zip` 是核心库发行包，不能交给 `kpackagetool6` 安装。

### 安装、升级与卸载

**首次安装：**

```sh
kpackagetool6 -t Plasma/Wallpaper \
  -i build-kde-package/adapters/kde/mirage-wallpaper-0.3.0.zip
```

**升级（已安装旧版本时必须用 `-u`，用 `-i` 会报错）：**

```sh
kpackagetool6 -t Plasma/Wallpaper \
  -u build-kde-package/adapters/kde/mirage-wallpaper-0.3.0.zip
```

升级后需重启 `plasmashell` 以加载新的 `.so`：

```sh
systemctl --user restart plasma-plasmashell
# 没有 systemd 用户服务时：
# kquitapp6 plasmashell && kstart plasmashell
```

**卸载：**

```sh
kpackagetool6 -t Plasma/Wallpaper -r org.mirage.wallpaper
```

安装完成后，在“配置桌面与壁纸”中选择 **MirageWallpaper**。使用 Vulkan 后端时的驱动与 `QT_VULKAN_DEVICE_EXTENSIONS` 配置见 [`adapters/kde/README.md`](adapters/kde/README.md)。

## 目录结构

```text
include/         公开 C ABI 头文件
protocol/        mirage-display-v1 协议 XML
src/             核心库（编解码、协议、broker、consumer、producer、同步）
gpu/             EGL / Vulkan DMA-BUF 工具
adapters/kde/    KDE Plasma 6 适配器（QML 插件 + 壁纸包）
adapters/wayland/ 通用 Wayland layer-shell 适配器（独立 CLI）
examples/        headless consumer 和 mock broker 示例
tests/           单元测试
docs/            架构、协议与适配器文档
website/         文档网站（Astro + Starlight）
```

## 文档与贡献

- [架构与实现状态](docs/ARCHITECTURE.md)
- [协议说明](docs/protocol.md)
- [适配器职责与边界](docs/adapters.md)
- [KDE 适配器详情与 Vulkan 配置](adapters/kde/README.md)
- [Wayland layer-shell 适配器](adapters/wayland/README.md)

项目处于早期阶段，反馈问题请提交 [Issue](https://github.com/elysia-best/MirageLinuxDisplay/issues/new/choose)，附上发行版、会话类型（X11/Wayland）、复现步骤和日志。

提交 PR 前请确认：

1. 核心库在 `-Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Werror` 下无警告通过；
2. `ctest --test-dir build --output-on-failure` 全量通过；
3. `include/` 下的 C ABI 如有变更，同步更新版本号、协议 XML 和文档；
4. 不要提交构建目录、`_CPack_*` 或生成的 `.zip`。

## 许可证

KDE 壁纸包（[`adapters/kde/wallpaper/metadata.json`](adapters/kde/wallpaper/metadata.json)）声明 **GPL-3.0-or-later**。

本项目与 Valve、Steam 或 Wallpaper Engine 无关。
