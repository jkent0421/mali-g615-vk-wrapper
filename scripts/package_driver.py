#!/usr/bin/env python3
"""Package libvulkan_mali_g615.so and meta.json into an adrenotools driver zip."""

import argparse
import pathlib
import sys
import zipfile


def main() -> int:
    parser = argparse.ArgumentParser(description="Package Mali-G615 Vulkan wrapper zip")
    parser.add_argument("--so", required=True, help="Path to built libvulkan_mali_g615.so")
    parser.add_argument("--meta", default="meta.json", help="Path to meta.json")
    parser.add_argument("--out", default="mali-g615-vk-wrapper-v0.1.0.zip", help="Output zip path")
    args = parser.parse_args()

    so_path = pathlib.Path(args.so)
    meta_path = pathlib.Path(args.meta)
    out_path = pathlib.Path(args.out)

    if not so_path.is_file():
        print(f"Error: shared library not found: {so_path}", file=sys.stderr)
        return 1
    if not meta_path.is_file():
        print(f"Error: meta.json not found: {meta_path}", file=sys.stderr)
        return 1

    with zipfile.ZipFile(out_path, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        zf.write(meta_path, arcname="meta.json")
        zf.write(so_path, arcname="libvulkan_mali_g615.so")

    print(f"Packaged driver: {out_path} ({out_path.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
