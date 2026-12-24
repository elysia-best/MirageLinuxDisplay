# 通用 Wayland layer-shell 显示适配器

`mirage-wayland-layer-shell` 是面向没有桌面壳层壁纸 API 的合成器的通用消费者。它直接使用 `libwayland-client` 连接合成器，在每个输出上创建一个 `wlr-layer-shell-unstable-v1` 背景层表面，通过 EGL/GLES2 和 `md_egl_importer_*` 显示 `mirage-display-v1` 的 DMA-BUF 帧。

它不链接 `adapters/kde` 的任何源码或 QML 模块，只复用公开的 `libmirage-display` 与 EGL 导入库，并在本目录维护自己的 Wayland 协议 XML 和状态机。

## 依赖

- CMake >= 3.20，`pkg-config`，C++20 编译器
- `wayland-client`、`wayland-egl`、`wayland-scanner`
- EGL 与 GLESv2 开发库
- 合成器需提供 `zwlr_layer_shell_v1`；启用指针位置回传时还需 `ext-output-image-capture-source-v1` 与 `ext-image-copy-capture-v1`

所需协议 XML 随源码保存在 [`protocols/`](protocols/)，构建时由 `wayland-scanner` 生成客户端代码到构建目录，不写入源码目录。layer-shell 与 capture-source 生成的接口表还引用 `xdg_popup` 和 foreign-toplevel handle 接口，因此构建同时生成这两份上游协议的桩代码，不对生成表做任何修改。

## 构建

适配器默认关闭。仅在显式启用时构建：

```sh
cmake -S . -B build-wayland -G Ninja \
  -DMIRAGE_DISPLAY_PLUGIN_WAYLAND=ON \
  -DMIRAGE_DISPLAY_WITH_EGL=ON
cmake --build build-wayland --target mirage-wayland-layer-shell
```

该选项要求 `MIRAGE_DISPLAY_WITH_EGL=ON`；关闭选项时核心库、KDE 适配器和现有测试的构建、安装与打包行为不变。

## 参数

```text
--socket PATH           broker Unix socket；缺省为
                        $XDG_RUNTIME_DIR/mirage-wallpaper/display-v1.sock
--wayland-display NAME  传给 wl_display_connect 的显示名；缺省使用 libwayland 默认连接
--output NAME           只管理指定 wl_output；缺省管理所有输出
--pointer-position      启用基于 ext-image-copy-capture 的指针位置回传
--help                  打印参数说明
```

程序不读取其它环境变量来探测运行配置。未提供 `--socket` 且 `XDG_RUNTIME_DIR` 缺失时直接报错退出。

## 表面语义

- 每个选中输出的 layer 固定为 `background`，四边锚定，排他区域为 `0`。
- 键盘交互固定为 `none`，输入区域清空；壁纸不参与焦点、按键或指针点击分发。
- `configure` 确认后按输出逻辑尺寸创建 `wl_egl_window`；缓冲区按输出的 `wl_output.scale` 放大，由合成器缩放回逻辑坐标。
- 收到 `closed` 或输出被移除时销毁该输出的表面、GPU 资源和 broker 会话；合成器断开时按固定间隔重新连接。
- `SIGINT` / `SIGTERM` 触发正常销毁流程后退出。

## 指针位置限制

`--pointer-position` 只在合成器同时提供 `ext-output-image-capture-source-v1`、`ext-image-copy-capture-v1` 且 seat 具有 pointer capability 时工作；任一条件缺失都会在启动时报错，不使用其它协议兜底。

适配器只为每个输出创建 `ext_image_copy_capture_cursor_session_v1`，处理 `enter`、`leave`、`position` 和 `hotspot` 事件。`position` 按协议给出的已变换缓冲像素坐标直接作为输出物理像素坐标，通过 `md_display_send_pointer_motion` 回传，时间戳为单调微秒时钟，修饰符固定为零。适配器不发送按钮、滚轮、拖动或按键状态，也只声明 `MD_INPUT_POINTER_MOTION` 能力。

## 为什么不提供 Vulkan 后端

该适配器运行在纯 Wayland 客户端进程中，EGL/GLES2 是当前项目唯一已有的通用 Wayland 窗口表面与 DMA-BUF 导入路径。Vulkan 导入需要另建实例/设备与窗口系统集成，并会扩大本适配器的协议和 GPU 状态机；因此本次只实现 EGL/GLES2，不做运行时后端探测或切换。

