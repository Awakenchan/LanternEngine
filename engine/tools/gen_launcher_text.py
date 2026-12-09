# SPDX-License-Identifier: GPL-3.0-or-later
import json
import os
import sys

ENGINE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ROOT = os.path.dirname(ENGINE)
KEYS = os.path.join(ENGINE, "tests", "golden", "ingame", "text-keys.txt")
CATALOGS = os.path.join(ROOT, "launcher", "LanternLauncher", "Localization")
OUT = os.path.join(ENGINE, "gpu", "shim", "engine", "launcher_text.inc")
CODES = ["de", "es", "fr", "it", "pl", "pt-BR", "tr", "ru", "uk", "ja", "ko", "zh-CN", "zh-TW"]


def unescape(line):
    out, i = [], 0
    while i < len(line):
        if line[i] == "\\" and i + 1 < len(line):
            out.append("\n" if line[i + 1] == "n" else line[i + 1])
            i += 2
        else:
            out.append(line[i])
            i += 1
    return "".join(out)


def literal(text):
    out = ['"']
    for ch in text:
        if ch == "\\":
            out.append("\\\\")
        elif ch == '"':
            out.append('\\"')
        elif ch == "\n":
            out.append("\\n")
        elif ord(ch) < 0x20:
            out.append("\\%03o" % ord(ch))
        else:
            out.append(ch)
    out.append('"')
    return "".join(out)


def main():
    with open(KEYS, encoding="utf-8") as f:
        keys = [unescape(line.rstrip("\n").rstrip("\r")) for line in f if line.strip()]
    lines = ["// SPDX-License-Identifier: GPL-3.0-or-later"]
    names = []
    for code in CODES:
        with open(os.path.join(CATALOGS, code + ".json"), encoding="utf-8-sig") as f:
            catalog = json.load(f)
        name = "kText_" + code.replace("-", "_")
        entries = [(k, catalog[k]) for k in keys if isinstance(catalog.get(k), str) and catalog[k] != k]
        lines.append("inline constexpr Entry %s[] = {" % name)
        for english, text in entries:
            lines.append("    {%s, %s}," % (literal(english), literal(text)))
        lines.append("};")
        names.append((code, name))
    lines.append("inline constexpr Language kLanguages[] = {")
    for code, name in names:
        lines.append("    {%s, %s, sizeof(%s) / sizeof(%s[0])}," % (literal(code), name, name, name))
    lines.append("};")
    text = "\n".join(lines) + "\n"
    if len(sys.argv) > 1 and sys.argv[1] == "--check":
        with open(OUT, encoding="utf-8") as f:
            current = f.read().replace("\r\n", "\n")
        if current != text:
            print("launcher_text.inc is not what tools/gen_launcher_text.py makes from the launcher's catalogs")
            return 1
        print("launcher_text.inc matches the launcher's catalogs")
        return 0
    with open(OUT, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
