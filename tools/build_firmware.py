#!/usr/bin/env python3
"""Regenerate the controller's embedded web assets and firmware bundle."""

from pathlib import Path
import zipfile


ROOT = Path(__file__).resolve().parents[1]
FIRMWARE_DIR = ROOT / "firmware" / "DivePlan_Controller"
HEADER_PATH = FIRMWARE_DIR / "web_assets.h"
ARCHIVE_PATH = ROOT / "DivePlan_Controller.zip"
ASSETS = (
    ("index.html", "kDivePlanIndexHtml"),
    ("style.css", "kDivePlanStyleCss"),
    ("app.js", "kDivePlanAppJs"),
    ("scene.js", "kDivePlanSceneJs"),
    ("mission.js", "kDivePlanMissionJs"),
)
FIRMWARE_FILES = ("DivePlan_Controller.ino", "README.txt", "web_assets.h")
CHUNK_SIZE = 1000


def cpp_string(value):
    return (value.replace("\\", "\\\\")
            .replace('"', '\\"')
            .replace("\n", "\\n"))


def write_web_assets():
    lines = ["#pragma once", "#include <Arduino.h>", ""]
    for filename, constant in ASSETS:
        content = (ROOT / filename).read_text(encoding="utf-8")
        lines.append(f"const char {constant}[] PROGMEM =")
        chunks = [content[index:index + CHUNK_SIZE]
                  for index in range(0, len(content), CHUNK_SIZE)]
        for index, chunk in enumerate(chunks):
            suffix = ";" if index == len(chunks) - 1 else ""
            lines.append(f'  "{cpp_string(chunk)}"{suffix}')
        lines.append("")
    HEADER_PATH.write_text("\n".join(lines).rstrip() + "\n", encoding="utf-8")


def write_firmware_bundle():
    with zipfile.ZipFile(ARCHIVE_PATH, "w", compression=zipfile.ZIP_DEFLATED) as bundle:
        for filename in FIRMWARE_FILES:
            source = FIRMWARE_DIR / filename
            bundle.write(source, f"DivePlan_Controller/{filename}")


def main():
    missing = [str(FIRMWARE_DIR / name) for name in FIRMWARE_FILES
               if not (FIRMWARE_DIR / name).is_file()]
    if missing:
        raise SystemExit("Missing firmware source files: " + ", ".join(missing))
    write_web_assets()
    write_firmware_bundle()


if __name__ == "__main__":
    main()
