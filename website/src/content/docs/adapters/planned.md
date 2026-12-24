---
title: 规划中的适配器
description: GNOME Shell、MirageWallpaper X11 所有权移除与后续适配器计划。
---

以下工作仍在规划阶段；layer-shell 通用消费者已作为
[`mirage-wayland-layer-shell`](/adapters/wayland/) 实现。

## GNOME Shell

规划为一个 Shell 扩展加原生纹理导入助手：把纹理插入 Shell 自有的背景 actor，在观察舞台事件时返回 `Clutter.EVENT_PROPAGATE`，并从 Shell/Mutter 接口读取窗口与工作区状态。如果某个 GNOME X11 版本暴露了所需 Shell API，就沿用同一扩展路径，不引入根窗口渲染器。

## 移除 MirageWallpaper 对直接 X11 的所有权

等上游渲染器接入 `mirage-display-v1` 生产者路径后，移除 MirageWallpaper 对裸 X11 桌面的直接所有权。

## 相关

- [适配器边界](/adapters/boundary/)
- [架构总览](/guides/architecture/)
