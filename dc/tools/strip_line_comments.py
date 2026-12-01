#!/usr/bin/env python3
"""Mirrors the decomp's C sources with their // comments removed.

IDO's preprocessor, run with -E, leaves // comments in its output and reads an apostrophe
inside one ("Don't") as the start of a character constant, which hides the next lines'
directives from it. The real IDO build never runs -E, so the decomp has many of these.
Removing the comments (line breaks kept, so line numbers still match) avoids it.

Usage: strip_line_comments.py <decomp root> <mirror root> <dir>...
Only files newer than their mirror copy are rewritten.
"""
import os
import sys

EXTS = (".c", ".h", ".def", ".inc")


def strip(text):
    out = []
    i, n = 0, len(text)
    while i < n:
        c = text[i]
        if c == "/" and i + 1 < n and text[i + 1] == "/":
            # A line comment: up to the line break (a backslash before it continues it)
            j = i + 2
            while j < n and text[j] != "\n":
                if text[j] == "\\" and j + 1 < n and text[j + 1] == "\n":
                    out.append("\n")  # keep the line count; the next line is comment too
                    j += 2
                    continue
                j += 1
            i = j
            continue
        if c == "/" and i + 1 < n and text[i + 1] == "*":
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            out.append(text[i:j])
            i = j
            continue
        if c in "\"'":
            # A string or character literal, escapes included, never past the line's end
            j = i + 1
            while j < n and text[j] != c and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            j = min(j + 1, n) if j < n and text[j] == c else j
            out.append(text[i:j])
            i = j
            continue
        out.append(c)
        i += 1
    return "".join(out)


def main():
    src_root, dst_root, dirs = sys.argv[1], sys.argv[2], sys.argv[3:]
    written = 0
    for d in dirs:
        for base, _, files in os.walk(os.path.join(src_root, d)):
            for name in files:
                if not name.endswith(EXTS):
                    continue
                src = os.path.join(base, name)
                dst = os.path.join(dst_root, os.path.relpath(src, src_root))
                if os.path.exists(dst) and os.path.getmtime(dst) >= os.path.getmtime(src):
                    continue
                os.makedirs(os.path.dirname(dst), exist_ok=True)
                with open(src, encoding="latin-1") as f:
                    text = f.read()
                with open(dst, "w", encoding="latin-1") as f:
                    f.write(strip(text))
                written += 1
    print(f"strip_line_comments: {written} files written")


if __name__ == "__main__":
    main()
