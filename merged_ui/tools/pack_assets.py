# -*- coding: utf-8 -*-
"""把页面用到的 assets 贴图打包成 assets/resources.js（data URI），
让 index.html 双击 file:// 直接打开也能安全地把贴图交给 WebGL（file:// 下直接读图片会污染画布）。
更新 assets/ 里的贴图后在本目录执行：python tools/pack_assets.py
"""
import base64, json, pathlib

ROOT = pathlib.Path(__file__).resolve().parent.parent
ITEMS = {
    "bg":   ROOT / "assets" / "Dome_BG.webp",      # 穹顶底图
    "back": ROOT / "assets" / "ui" / "back.webp",   # 左上角「← 返回」按钮（F:\phi\Texture2D\DOME Back.png）
    "collectionLocked": ROOT / "assets" / "ui" / "collection_locked.webp",  # 收藏品锁定六边形（F:\phi\Texture2D\CollectionLocked.png）
    "triangle": ROOT / "assets" / "TriangleRound.webp",   # 动态三角粒子（F:\phi\Texture2D\TriangleRound.webp）
    "noise": ROOT / "assets" / "NoiseForDomeBG.webp",   # 网格内部填充（BakedMosaic 噪声，sharedassets28:15）
    "user": ROOT / "assets" / "user.webp",               # 中央六边形头像占位图
    "collectionBorder": ROOT / "assets" / "ui" / "collection_locked_border.webp",  # 中央六边形镂空边框（由 CollectionLocked.png 抠黑生成）
}

out = {}
for key, path in ITEMS.items():
    data = path.read_bytes()
    mime = "image/webp" if path.suffix.lower() == ".webp" else "image/png"
    out[key] = "data:" + mime + ";base64," + base64.b64encode(data).decode("ascii")

dst = ROOT / "assets" / "resources.js"
dst.write_text("window.RPCN_ASSETS = " + json.dumps(out, ensure_ascii=False) + ";\n", encoding="utf-8")
print("written", dst, dst.stat().st_size, "bytes")