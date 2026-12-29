#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成 tmallgenie_bridge 集成的 Home Assistant 品牌图标。

HA 2026.3 起，自定义集成可以自带品牌图片，放在
    custom_components/<domain>/brand/
本地图片优先于 brands.home-assistant.io CDN。本脚本生成：
    brand/icon.png      256x256（规范要求的正方形图标）
    brand/icon@2x.png   512x512（hDPI 版本）

图案为原创的「虚拟智能音箱」徽章：橙红渐变圆角方块 + 白色音箱机身
+ 灯带 + 喇叭圆环。不引用天猫精灵官方商标，也不使用 Home Assistant
品牌素材（自定义集成禁止使用 HA 品牌图片）。徽章自带底色，浅色/深色
主题都清晰，因此不额外生成 dark_icon.png。

规范要点（home-assistant/brands README）：
  - PNG、透明背景优先、四角透明、裁剪到主体、无空白边框
  - icon.png 必须 256x256，@2x 为 512x512
  - 尽量无损压缩；Pillow 无法写交错 PNG，此处用 optimize=True

用法： python tools/make_icon.py
依赖： Pillow（本机托管 Python 3.13.12 已内置 13.0.0）
"""
from pathlib import Path

from PIL import Image, ImageDraw

# 超采样倍率：先在大画布上绘制，再 LANCZOS 缩小，得到平滑边缘。
SS = 4

# 逻辑坐标基于 256x256 画布，绘制时统一乘 SS。
BASE = 256

# 配色：橙红渐变，呼应天猫精灵的暖色系但不复制其商标图形。
TOP = (255, 138, 40)      # #FF8A28
BOTTOM = (241, 62, 46)    # #F13E2E
WHITE = (255, 255, 255, 255)
ACCENT = (246, 92, 40, 255)  # 音箱内部细节，与底色同系


def scaled(box):
    """把 256 坐标系的矩形/坐标缩放为超采样画布坐标。"""
    return tuple(int(v * SS) for v in box)


def rounded(draw, box, radius, fill):
    draw.rounded_rectangle(scaled(box), radius=int(radius * SS), fill=fill)


def circle(draw, box, fill=None, outline=None, width=0):
    draw.ellipse(scaled(box), fill=fill, outline=outline, width=int(width * SS))


def render(size: int) -> Image.Image:
    """渲染指定边长的 RGBA 图标。size 必须是 BASE 的整数倍。"""
    k = size / BASE
    s = SS * k            # 相对 256 逻辑坐标的总缩放
    canvas = size * SS

    # 1) 竖直渐变底色，逐行填充（超采样画布上仍是整数行）。
    grad = Image.new("RGBA", (canvas, canvas), (0, 0, 0, 0))
    gd = ImageDraw.Draw(grad)
    for y in range(canvas):
        t = y / (canvas - 1)
        color = tuple(int(TOP[i] + (BOTTOM[i] - TOP[i]) * t) for i in range(3))
        gd.line([(0, y), (canvas, y)], fill=color + (255,))

    # 2) 圆角遮罩：四角透明，主体铺满画布（满足「裁剪到内容」）。
    mask = Image.new("L", (canvas, canvas), 0)
    ImageDraw.Draw(mask).rounded_rectangle(
        (0, 0, canvas - 1, canvas - 1), radius=int(56 * s), fill=255
    )
    badge = Image.new("RGBA", (canvas, canvas), (0, 0, 0, 0))
    badge.paste(grad, (0, 0), mask)

    d = ImageDraw.Draw(badge)

    # 3) 白色音箱机身：圆角矩形，居中略偏下，给顶部灯环留视觉重心。
    rounded(d, (72, 50, 184, 206), 30, WHITE)

    # 4) 顶部灯带（橙色圆角细条）——智能音箱的标志性灯环抽象。
    rounded(d, (102, 72, 154, 84), 6, ACCENT)

    # 5) 喇叭圆环：外环 + 中心圆点，24px 小尺寸下仍是清晰的一个「圆」。
    circle(d, (100, 110, 156, 166), outline=ACCENT, width=9)
    circle(d, (120, 130, 136, 146), fill=ACCENT)

    # 6) 底部两枚小指示灯，平衡构图。
    circle(d, (108, 182, 118, 192), fill=ACCENT)
    circle(d, (138, 182, 148, 192), fill=ACCENT)

    # 7) 缩小到目标尺寸，得到抗锯齿边缘。
    return badge.resize((size, size), Image.LANCZOS)


def main():
    out = Path(__file__).resolve().parent.parent / "ha" / "custom_components" \
          / "tmallgenie_bridge" / "brand"
    out.mkdir(parents=True, exist_ok=True)
    for name, size in (("icon.png", 256), ("icon@2x.png", 512)):
        path = out / name
        render(size).save(path, "PNG", optimize=True)
        print(f"{path}  {size}x{size}  {path.stat().st_size} bytes")


if __name__ == "__main__":
    main()
