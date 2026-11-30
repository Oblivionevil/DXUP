#!/usr/bin/env python3
"""Count what the Direct3D 11 suite's registered tests actually assert.

The audit leans on this number, so it is a script and not a claim. The method,
in full, is:

  1. registration rows come from the raw text: every {"name", &Dx11TestApp::func}
     row in dx11_test_app.cpp, which is the list runSuite actually runs.
  2. comments and string literals are then blanked out, so a helper named in
     prose or inside a shader R"( )" cannot be counted as an assertion.
  3. a test's body runs from its "bool func(" definition to the next registered
     test's definition.
  4. a body is counted as pixel-checking when it calls one of the colour
     helpers; otherwise as reading back when it maps, locks or waits on a
     resource; otherwise as silent, and a silent body that starts a child
     process is counted apart, because the child may read pixels for it.

Usage:
  python assertion_census.py [src/tests/dx11_test_app.cpp]

Exit codes: 0 always, unless the file cannot be read (2). It is a report.
"""

import os
import re
import sys

COLOUR = ("expectTexturePixel(", "readBackPixel(", "pixelNear(")
READBACK = ("->Map(", ".Map(", "GetData(", "LockRect(", "memcmp(", "readBackUints(")
CHILD = ("runChildProcess(", "runChildWithConfig(", "runSelf(")


def strip_cpp(text):
    out = []
    i = 0
    length = len(text)
    while i < length:
        char = text[i]
        pair = text[i:i + 2]
        if pair == "//":
            end = text.find("\n", i)
            end = length if end < 0 else end
        elif pair == "/*":
            end = text.find("*/", i + 2)
            end = length if end < 0 else end + 2
        elif char == "R" and text[i + 1:i + 2] == '"':
            paren = text.find("(", i)
            if paren < 0:
                end = i + 1
            else:
                delimiter = text[i + 2:paren]
                end = text.find(")" + delimiter + '"', paren)
                end = length if end < 0 else end + len(delimiter) + 2
        elif char in '"\'':
            end = i + 1
            while end < length:
                if text[end] == "\\":
                    end += 2
                    continue
                if text[end] == char:
                    end += 1
                    break
                if text[end] == "\n":
                    break
                end += 1
        else:
            out.append(char)
            i += 1
            continue
        out.append("".join("\n" if ch == "\n" else " " for ch in text[i:end]))
        i = end
    return "".join(out)


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else os.path.join("src", "tests", "dx11_test_app.cpp")
    try:
        text = open(path, encoding="utf-8", errors="replace").read()
    except OSError as error:
        sys.stderr.write("error: cannot read %s: %s\n" % (path, error.strerror or error))
        return 2

    registered = re.findall(r'\{"(\w+)",\s*&Dx11TestApp::(\w+)\}', text)
    lines = strip_cpp(text).splitlines()
    definition = {}
    for index, line in enumerate(lines):
        match = re.match(r"\s*bool (\w+)\s*\(", line)
        if match and match.group(1) not in definition:
            definition[match.group(1)] = index
    starts = sorted(definition[func] for _, func in registered if func in definition)

    buckets = {"colour": [], "readback": [], "child": [], "silent": [], "missing": []}
    for name, func in registered:
        start = definition.get(func)
        if start is None:
            buckets["missing"].append(name)
            continue
        end = next((value for value in starts if value > start), len(lines))
        body = "\n".join(lines[start:end])
        if any(token in body for token in COLOUR):
            buckets["colour"].append(name)
        elif any(token in body for token in READBACK):
            buckets["readback"].append(name)
        elif any(token in body for token in CHILD):
            buckets["child"].append(name)
        else:
            buckets["silent"].append(name)

    print("%s" % path)
    print("  registered test entries        : %d" % len(registered))
    print("  asserts a colour pixel         : %d" % len(buckets["colour"]))
    print("  maps/locks/waits, no colour    : %d" % len(buckets["readback"]))
    print("  silent, starts a child process : %d" % len(buckets["child"]))
    print("  silent, nothing at all         : %d" % len(buckets["silent"]))
    if buckets["missing"]:
        print("  registered but no definition   : %d %s"
              % (len(buckets["missing"]), ", ".join(buckets["missing"])))
    total = sum(len(value) for value in buckets.values())
    print("  total                          : %d" % total)
    print("")
    print("  silent but starts a child: %s" % ", ".join(buckets["child"]))
    print("")
    print("  silent with nothing: %s" % ", ".join(buckets["silent"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
