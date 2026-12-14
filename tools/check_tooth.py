#!/usr/bin/env python3
"""check_tooth.py —— 校验 tooth.json（Lip 包清单）与仓库实际产物一致。

参考 HologramLib/tools/check_tooth.py 的校验思路：tooth.json 一旦与打包脚本、
manifest 版本或压缩包布局脱节，用户 `lip install github.com/Cascatelle/LLLayerRidge`
就会装到残缺/落错目录的包，所以把这几处放进校验：

  1. format_version / format_uuid 与官方 schema 的 const 一致（格式 3 的固定标记）
  2. version 与 manifest.json / xmake.lua 的 mod_version 一致
  3. 发布包文件名与 tools/package_release.ps1 的产物一致
  4. placements 与压缩包实际布局一致（压缩包根直接是 manifest.json → src "." → mods/LLLayerRidge）
  5. 依赖写的是客户端 LeviLamina（#client）
  6. package_github.py 会把 tooth.json 带进源码包

用法：
  python tools/check_tooth.py
"""
from __future__ import annotations

import io
import json
import os
import re
import sys
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
TOOTH = os.path.join(ROOT, "tooth.json")
MANIFEST = os.path.join(ROOT, "bin", "LLLayerRidge", "manifest.json")
XMAKE = os.path.join(ROOT, "xmake.lua")
PACK = os.path.join(ROOT, "tools", "package_release.ps1")
GITHUB = os.path.join(ROOT, "tools", "package_github.py")

# 官方 schema 常量（LiteLDev/lip manifests 的 tooth v3 固定值，不是每个包自己的 UUID）
FORMAT_VERSION = 3
FORMAT_UUID = "289f771f-2c9a-4d73-9f3f-8492495a924d"
EXPECTED = {
    "tooth": "github.com/Cascatelle/LLLayerRidge",
    "dest": "mods/LLLayerRidge",
    "zip_suffix": "-Windows-x64.zip",
    "client_dep": "github.com/LiteLDev/LeviLamina#client",
    "preserve": "mods/LLLayerRidge/config/config.json",
}


def fail(msg: str) -> int:
    print("[tooth] " + msg)
    return 1


def read_version() -> str:
    if os.path.isfile(MANIFEST):
        manifest = json.loads(io.open(MANIFEST, encoding="utf-8").read())
        return str(manifest.get("version", ""))
    text = io.open(XMAKE, encoding="utf-8").read()
    match = re.search(r'local\s+mod_version\s*=\s*"([^"]+)"', text)
    return match.group(1) if match else ""


def main() -> int:
    if not os.path.isfile(TOOTH):
        return fail("缺少 tooth.json")
    try:
        tooth = json.loads(io.open(TOOTH, encoding="utf-8").read())
    except Exception as err:  # noqa: BLE001 - 逐条报出便于定位
        return fail(f"tooth.json 不是合法 JSON: {err}")

    checks = [
        ("format_version", tooth.get("format_version"), FORMAT_VERSION),
        ("format_uuid", tooth.get("format_uuid"), FORMAT_UUID),
        ("tooth", tooth.get("tooth"), EXPECTED["tooth"]),
    ]
    for label, got, want in checks:
        if got != want:
            return fail(f"{label} 不一致：tooth={got!r}，应为 {want!r}")

    version = tooth.get("version", "")
    manifest_version = read_version()
    if not manifest_version:
        return fail("读不到版本：bin/LLLayerRidge/manifest.json 与 xmake.lua 都没有 mod_version")
    if version != manifest_version:
        return fail(f"version 与构建版本不一致：tooth={version!r}，构建={manifest_version!r}")

    variants = tooth.get("variants") or []
    if len(variants) != 1:
        return fail(f"variants 应为 1 个（客户端 win-x64），当前 {len(variants)} 个")
    variant = variants[0]
    if variant.get("platform") != "win-x64":
        return fail(f"platform 应为 win-x64，当前 {variant.get('platform')!r}")
    if variant.get("label"):
        return fail("单变体不应带 label（带 label 的变体需要手动选择）")

    deps = variant.get("dependencies") or {}
    if EXPECTED["client_dep"] not in deps:
        return fail(f"缺少客户端依赖 {EXPECTED['client_dep']}（服务端包会误装到 plugins/）")

    assets = variant.get("assets") or []
    if len(assets) != 1 or assets[0].get("type") != "zip":
        return fail("assets 应为 1 个 zip")
    urls = assets[0].get("urls") or []
    if len(urls) != 1:
        return fail("assets.urls 应为 1 条")
    zip_name = f"LLLayerRidge-{version}{EXPECTED['zip_suffix']}"
    # URL 里是 {{version}} 占位；实际资产名由 package_release.ps1 用 manifest.version 生成。
    url_name = f"LLLayerRidge-{{{{version}}}}{EXPECTED['zip_suffix']}"
    if not urls[0].endswith("/" + url_name):
        return fail(f"发布包 URL 应以 /{url_name} 结尾，当前 {urls[0]!r}")
    if "/releases/download/v{{version}}/" not in urls[0]:
        return fail(f"发布包 URL 的 tag 段应为 v{{{{version}}}}（Lip 只认 v<semver> tag），当前 {urls[0]!r}")

    placements = assets[0].get("placements") or []
    if len(placements) != 1:
        return fail("placements 应为 1 条")
    place = placements[0]
    if place.get("type") != "dir":
        return fail("placements.type 应为 dir")
    if place.get("src") != ".":
        return fail(f"3LR 发布包根目录直接是 manifest.json，placements.src 应为 '.'，当前 {place.get('src')!r}")
    if (place.get("dest") or "").replace("\\", "/").rstrip("/") != EXPECTED["dest"]:
        return fail(f"placements.dest 应为 {EXPECTED['dest']}，当前 {place.get('dest')!r}")
    if EXPECTED["preserve"] not in (variant.get("preserve_files") or []):
        return fail(f"preserve_files 应保留 {EXPECTED['preserve']}（升级不能覆盖用户配置）")

    pack = io.open(PACK, encoding="utf-8").read()
    if "LLLayerRidge-$($manifest.version)-Windows-x64.zip" not in pack:
        return fail("tools/package_release.ps1 的产物文件名与 tooth.json 不一致")
    if "'resources/3lr_pause'" not in pack or "resource_packs/3lr_pause/$relative" not in pack:
        return fail("tools/package_release.ps1 未按 resource_packs/3lr_pause/ 布局打包（压缩包布局变化时请同步 tooth 校验）")
    github = io.open(GITHUB, encoding="utf-8").read()
    if "'tooth.json'" not in github:
        return fail("tools/package_github.py 的 INCLUDE 里缺 tooth.json（发布源码树会漏掉清单）")

    local_zip = os.path.join(ROOT, "bin", zip_name)
    if os.path.isfile(local_zip):
        with zipfile.ZipFile(local_zip) as zf:
            names = set(zf.namelist())
        for required in ("manifest.json", "lllayerridge.dll", "resource_packs/3lr_pause/manifest.json"):
            if required not in names:
                return fail(f"发布包 {zip_name} 里缺少 {required}（与 placements.src='.' 不符）")

    print(
        "[tooth] 通过："
        f"{tooth['tooth']} {version} → {EXPECTED['dest']}"
        f"（zip={zip_name}，格式 {tooth['format_version']} 标记 {tooth['format_uuid']}）"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
