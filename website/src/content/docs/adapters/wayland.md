---
title: Wayland layer-shell 适配器
description: 通用 Wayland layer-shell CLI 的构建、参数、协议要求与限制。
---

`mirage-wayland-layer-shell` 面向没有桌面壳层壁纸 API 的 Wayland 合成器。它不依赖桌面环境插件，直接使用 `libwayland-client`，在每个输出上创建 `zwlr_layer_shell_v1` 背景层，并通过 EGL/GLES2 显示 `mirage-display-v1` DMA-BUF 帧。

仓库源码与完整说明见 [`adapters/wayland/README.md`](https://github.com/elysia-best/MirageLinuxDisplay/blob/master/adapters/wayland/README.md)。

## 依赖与构建

需要 `wayland-client`、`wayland-egl`、`wayland-scanner`、EGL/GLESv2 开发库，以及合成器提供的 `zwlr_layer_shell_v1`。适配器默认关闭，需显式启用：

```sh
cmake -S . -B build-wayland -G Ninja \
  -DMIRAGE_DISPLAY_PLUGIN_WAYLAND=ON \
  -DMIRAGE_DISPLAY_WITH_EGL=ON
cmake --build build-wayland --target mirage-wayland-layer-shell
```

## 参数

```text
--socket PATH           broker socket；缺省为 $XDG_RUNTIME_DIR/mirage-wallpaper/display-v1.sock
--wayland-display NAME  传给 wl_display_connect 的显示名
--output NAME           只管理指定 wl_output
--pointer-position      启用 ext-image-copy-capture 指针位置回传
--help                  打印参数说明
```

## 限制

- 表面固定为 `background` 层、四边锚定、排他区域为 `0`、键盘交互为 `none`，输入区域清空。
- 指针位置回传要求 `ext-output-image-capture-source-v1`、`ext-image-copy-capture-v1` 与 pointer capability；缺失时启动报错，不回退其它协议。
- 只回传指针移动，不发送按钮、滚轮、拖动或按键状态。
- 仅实现 EGL/GLES2 导入，不提供 Vulkan 后端，也不做运行时后端探测。

## 相关

- [适配器边界](/adapters/boundary/)
- [架构总览](/guides/architecture/)

