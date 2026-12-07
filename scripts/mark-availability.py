#!/usr/bin/env python3
"""Marks every top-level declaration of the given Swift files as needing
iOS/macOS 26, so the vendored Screen Sharing code (written for those) builds
into an app that runs on older systems and is only used where available.

Idempotent: a declaration already marked is left alone.
"""
import re
import sys

MARK = "@available(iOS 26.0, macOS 26.0, macCatalyst 26.0, visionOS 26.0, *)"
DECL = re.compile(
    r"^(?:(?:public|package|internal|private|fileprivate|open|final|nonisolated|indirect|"
    r"@[A-Za-z_]+(?:\([^)]*\))?)\s+)*"
    r"(?:struct|class|enum|actor|protocol|extension|func|var|let|typealias)\b"
)
ATTRIBUTE = re.compile(r"^@[A-Za-z_]+(?:\(.*\))?\s*$")


def mark(text: str) -> str:
    lines = text.split("\n")
    out = []
    for i, line in enumerate(lines):
        if DECL.match(line):
            # Above any attribute lines that belong to the declaration.
            start = len(out)
            while start > 0 and ATTRIBUTE.match(out[start - 1]):
                start -= 1
            block = out[start:]
            if not any(l.startswith("@available(iOS 26.0") for l in block):
                out.insert(start, MARK)
        out.append(line)
    return "\n".join(out)


for path in sys.argv[1:]:
    with open(path, encoding="utf-8") as f:
        text = f.read()
    marked = mark(text)
    if marked != text:
        with open(path, "w", encoding="utf-8") as f:
            f.write(marked)
