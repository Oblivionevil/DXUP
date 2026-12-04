#!/usr/bin/env python3
"""Check a dxup-visual-manifest/1 against the tree it describes.

The point of this script is that the audit cannot rot silently, and that it
cannot flatter itself. Two rules exist for the second reason:

  * a citation resolves only where the symbol is DEFINED. Comments and string
    literals are stripped first, so a decoy comment ("testX used to live here")
    or a name inside a shader cannot keep a dead citation alive, and a name
    that is only ever called (run, pixelNear) cannot pass for a definition.
  * an entry's strength is the WEAKEST across the apis it lists, and an entry
    may carry "vendors": evidence checked on one GPU vendor is not evidence on
    the others. --strict fails both, which is the whole point of --strict.

Usage:
  python visual_coverage.py --manifest PATH [--source-root DIR] [--strict]
                            [--allow-unverified IDS] [--allow-scoped IDS] [--json OUT]

Exit codes:
  0  clean: every required id has at least "sampled" evidence, or is explicitly
     allowed with --allow-unverified, and all evidence resolves
  1  an id is unverified / only sampled under --strict / vendor-scoped under
     --strict, or the evidence it names is stale
  2  a usage error: bad arguments, unreadable or malformed manifest, a missing
     required id, a duplicate id, a strength outside the schema, a strength that
     contradicts its per-api breakdown, or an output path that cannot be written
"""

import argparse
import json
import os
import re
import sys

REQUIRED_IDS = [
    "v1.geometry_raster",
    "v2.texture_sampling",
    "v3.blend_mrt",
    "v4.depth_stencil",
    "v5.clear_regions",
    "v6.copy_and_update",
    "v7.generate_mips",
    "v8.compute_uav",
    "v9.geometry_streamout",
    "v10.tessellation",
    "v11.msaa_resolve",
    "v12.srgb_gamma",
    "v13.renderscale_upscale",
    "v14.forced_msaa_sgssaa",
    "v15.pixel_output_mask",
    "v16.indirect_arguments",
    "v17.staging_roundtrip",
    "v18.present_path",
    "v19.sampler_overrides",
    "v20.d3d9_scene_ab",
    "v21.d3d9_fvf_stateblock",
    "v22.d3d9_texture_stage",
    "v23.d3d9_shaders",
    "v24.d3d9_backend_direct",
    "v25.d3d9_worker_thread",
    "v26.d3d8_scene_ab",
    "v27.ddraw_dx7_scene",
    "v28.vendor_skip_holes",
    "v29.capture_determinism",
    "v30.full_frame_coverage",
]

# Weakest to strongest. "unverified" sits below everything, so an id with no
# evidence can never pass, whatever strength the manifest claims for it.
STRENGTHS = ["unverified", "sampled", "image-diff", "pixel-tolerant", "pixel-exact"]
PASSING = set(STRENGTHS[1:])
# --strict raises the bar: a few sampled texels are too little to call a risk
# covered, so only a whole-frame or whole-subresource comparison passes.
STRICT_PASSING = {"image-diff", "pixel-tolerant", "pixel-exact"}
# The GPU vendors a card in the field can be. Evidence scoped to a subset of
# these is real evidence, but it does not cover the fleet, which is exactly the
# hole v28 exists to name; --strict refuses to ignore it.
ALL_VENDORS = ("nvidia", "amd", "intel")

SCHEMA = "dxup-visual-manifest/1"


def fail_usage(message):
    sys.stderr.write("usage error: %s\n" % message)
    sys.exit(2)


def strip_cpp(text):
    """Blank comments and string literals, keeping every newline and offset.

    A citation must land on code, not on prose or on shader source. Raw strings
    are stripped too: dx11_test_app.cpp holds most of its shaders as R"( )" and
    several of them mention names that also exist as functions.
    """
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


# A statement keyword can never be a return type, so a call statement such as
# "return pixelNear(a, b, 1);" cannot be mistaken for pixelNear's definition.
NOT_A_TYPE = {
    "return", "case", "else", "new", "delete", "throw", "if", "while", "for",
    "switch", "do", "goto", "sizeof", "co_return", "co_await", "co_yield",
}


def definition_patterns(symbol):
    name = re.escape(symbol)
    return [
        # Type Class::symbol(  -- an out-of-line member definition
        re.compile(r"\b[A-Za-z_]\w*::" + name + r"\s*\("),
        # [qualifiers] Type [*&] symbol(  -- free function or test method
        re.compile(r"^\s*(?:(?:static|inline|constexpr|virtual|explicit|extern)\s+)*"
                   r"[A-Za-z_][\w:<>,\*&\s]*?[\s\*&]+" + name + r"\s*\("),
        # [qualifiers] Type symbol[  or  Type symbol =  -- a table or a lambda
        re.compile(r"^\s*(?:(?:static|const|constexpr|volatile)\s+)*"
                   r"[A-Za-z_][\w:<>,\*&\s]*?[\s\*&]+" + name + r"\s*(?:\[|=)"),
    ]


def find_definition(stripped, symbol):
    """First line where symbol appears in a definition-like position, if any."""
    patterns = definition_patterns(symbol)
    freeform = pattern_freeform = patterns[1]
    for number, line in enumerate(stripped.splitlines(), 1):
        for pattern in patterns:
            match = pattern.search(line)
            if not match:
                continue
            if pattern is freeform:
                head = line[:match.start()].strip().split()
                if head and head[0] in NOT_A_TYPE:
                    continue
            return number
    return None


def candidate_roots(source_root, manifest_dir):
    """Roots to resolve a manifest path against, nearest-to-the-manifest first.

    Order matters and is deliberate: a manifest that sits next to a copy of the
    tree (a probe, a branch checkout) must resolve against THAT copy, never
    against the one the shell happens to be sitting in, or every probe and
    every CI run would silently measure the wrong sources.
    """
    roots = []
    for base in (manifest_dir, os.getcwd()):
        anchor = source_root if os.path.isabs(source_root) else os.path.join(base, source_root)
        anchor = os.path.normpath(anchor)
        for root in (anchor, os.path.dirname(anchor), os.path.dirname(os.path.dirname(anchor))):
            if root and root not in roots:
                roots.append(root)
    for root in (manifest_dir, os.getcwd()):
        if root not in roots:
            roots.append(root)
    return roots


def resolve_file(name, source_root, manifest_dir):
    """Find the file an entry names.

    Manifest paths are written relative to the repository root because that is
    the form a reader can copy into a shell. The candidates also accept
    src-relative and source-root-relative spellings, so the same manifest can be
    checked from any working directory, and the caller's tree order decides
    which copy wins.
    """
    if os.path.isabs(name):
        return name if os.path.isfile(name) else None
    for root in candidate_roots(source_root, manifest_dir):
        candidate = os.path.join(root, name)
        if os.path.isfile(candidate):
            return os.path.normpath(candidate)
    return None


def write_json(path, payload):
    try:
        with open(path, "w", encoding="utf-8") as handle:
            json.dump(payload, handle, indent=2)
            handle.write("\n")
    except OSError as error:
        # A reporter that cannot report is a usage error, not a failed audit:
        # a CI wrapper that reads only the exit code must not see 1 ("nothing
        # covers this") when the truth is "the output path is bad".
        fail_usage("cannot write %s: %s" % (path, error.strerror or error))


def main():
    parser = argparse.ArgumentParser(
        description="Check a dxup visual manifest against the test tree.",
        epilog="Exit 0 clean, 1 unverified or stale, 2 usage error.",
    )
    parser.add_argument("--manifest", required=True, help="path to visual_manifest.json")
    parser.add_argument("--source-root", default=None,
                        help="root the manifest's file paths are resolved against "
                             "(default: the manifest's own source_root field, else src/tests)")
    parser.add_argument("--strict", action="store_true",
                        help="require image-diff or better, and evidence that is not "
                             "scoped to a subset of GPU vendors")
    parser.add_argument("--allow-unverified", default="",
                        help="comma-separated ids accepted as known holes; this is the "
                             "gate mode for CI, and the list must only shrink")
    parser.add_argument("--allow-scoped", default="",
                        help="comma-separated ids whose vendor scope --strict may ignore")
    parser.add_argument("--json", dest="json_out", default=None,
                        help="also write the result as JSON to this path")
    args = parser.parse_args()

    try:
        with open(args.manifest, encoding="utf-8") as handle:
            manifest = json.load(handle)
    except OSError as error:
        fail_usage("cannot read manifest %s: %s" % (args.manifest, error.strerror or error))
    except ValueError as error:
        fail_usage("manifest is not valid JSON: %s" % error)

    if not isinstance(manifest, dict):
        fail_usage("manifest must be a JSON object")
    if manifest.get("schema") != SCHEMA:
        fail_usage("manifest schema is %r, expected %r" % (manifest.get("schema"), SCHEMA))
    entries = manifest.get("entries")
    if not isinstance(entries, list) or not entries:
        fail_usage("manifest has no entries")

    manifest_dir = os.path.dirname(os.path.abspath(args.manifest))
    source_root = args.source_root or manifest.get("source_root") or "src/tests"

    allow_unverified = {name.strip() for name in args.allow_unverified.split(",") if name.strip()}
    allow_scoped = {name.strip() for name in args.allow_scoped.split(",") if name.strip()}
    known = {entry.get("id") for entry in entries if isinstance(entry, dict)}
    for name in sorted((allow_unverified | allow_scoped) - known):
        fail_usage("--allow-* names an id the manifest does not have: %s" % name)

    seen = set()
    for entry in entries:
        if not isinstance(entry, dict):
            fail_usage("an entry is not a JSON object")
        for key in ("id", "looks_like", "apis", "verified_by", "strength", "note"):
            if key not in entry:
                fail_usage("entry %r has no %s" % (entry.get("id"), key))
        if entry["id"] in seen:
            fail_usage("duplicate id %s" % entry["id"])
        seen.add(entry["id"])
        if entry["strength"] not in STRENGTHS:
            fail_usage("%s: strength %r is not one of %s"
                       % (entry["id"], entry["strength"], ", ".join(STRENGTHS)))
        if not isinstance(entry["apis"], list) or not entry["apis"]:
            fail_usage("%s: apis must be a non-empty list" % entry["id"])
        if not isinstance(entry["verified_by"], list):
            fail_usage("%s: verified_by must be a list" % entry["id"])
        for evidence in entry["verified_by"]:
            if not isinstance(evidence, dict) or "file" not in evidence or "symbol" not in evidence:
                fail_usage("%s: every verified_by needs file and symbol" % entry["id"])
            if "line" in evidence and not isinstance(evidence["line"], int):
                fail_usage("%s: verified_by[].line must be an integer" % entry["id"])
        vendors = entry.get("vendors")
        if vendors is not None:
            if not isinstance(vendors, list) or not vendors:
                fail_usage("%s: vendors must be a non-empty list" % entry["id"])
            unknown = [name for name in vendors if name not in ALL_VENDORS]
            if unknown:
                fail_usage("%s: unknown vendor(s) %s, known are %s"
                           % (entry["id"], ", ".join(unknown), ", ".join(ALL_VENDORS)))
        per_api = entry.get("per_api")
        if per_api is not None:
            if not isinstance(per_api, dict):
                fail_usage("%s: per_api must be an object" % entry["id"])
            if set(per_api) != set(entry["apis"]):
                fail_usage("%s: per_api keys %s do not match apis %s"
                           % (entry["id"], sorted(per_api), sorted(entry["apis"])))
            for api, strength in per_api.items():
                if strength not in STRENGTHS:
                    fail_usage("%s: per_api[%s] is %r, not one of %s"
                               % (entry["id"], api, strength, ", ".join(STRENGTHS)))
            weakest = min(per_api.values(), key=STRENGTHS.index)
            if weakest != entry["strength"]:
                fail_usage("%s: strength is %r but its weakest api is %s at %r; an entry's "
                           "strength is the weakest across the apis it lists"
                           % (entry["id"], entry["strength"], weakest, weakest))
        elif len(entry["apis"]) > 1:
            fail_usage("%s lists %s but has no per_api breakdown, so its single strength "
                       "cannot be checked against them"
                       % (entry["id"], ", ".join(entry["apis"])))

    missing = [name for name in REQUIRED_IDS if name not in seen]
    if missing:
        fail_usage("manifest is missing required id(s): %s" % ", ".join(missing))
    extra = sorted(seen - set(REQUIRED_IDS))
    order = {name: index for index, name in enumerate(REQUIRED_IDS)}
    entries.sort(key=lambda item: order.get(item["id"], len(REQUIRED_IDS)))

    by_strength = {name: 0 for name in STRENGTHS}
    rows = []
    stale = 0
    allowed = set()

    for entry in entries:
        strength = entry["strength"]
        by_strength[strength] += 1
        resolved = []
        for evidence in entry["verified_by"]:
            path = resolve_file(evidence["file"], source_root, manifest_dir)
            line = None
            recorded_text = None
            if path:
                try:
                    with open(path, encoding="utf-8", errors="replace") as handle:
                        stripped = strip_cpp(handle.read())
                    line = find_definition(stripped, evidence["symbol"])
                    if line:
                        recorded_text = stripped.splitlines()[line - 1].strip()[:96]
                except OSError:
                    path = None
            record = {
                "file": evidence["file"],
                "symbol": evidence["symbol"],
                "resolved": bool(path and line),
            }
            if path:
                record["path"] = path
            if line:
                record["line"] = line
                record["text"] = recorded_text
                if "line" in evidence and evidence["line"] != line:
                    # The symbol still exists but moved: the anchor is stale, and
                    # the note's prose around it is probably wrong too.
                    record["resolved"] = False
                    record["reason"] = "moved from the recorded line %d" % evidence["line"]
                elif "line" not in evidence:
                    record["anchor"] = "unverified"
            elif path:
                record["reason"] = "no definition-like occurrence in the file"
            else:
                record["reason"] = "file not found"
            resolved.append(record)

        vendors = entry.get("vendors")
        scope = ",".join(vendors) if vendors else "all"
        uncovered = [name for name in ALL_VENDORS if vendors and name not in vendors]

        unresolved = [item for item in resolved if not item["resolved"]]
        stale += len(unresolved)
        if unresolved:
            verdict = "stale"
        elif not entry["verified_by"] or strength == "unverified":
            verdict = "unverified"
        elif uncovered:
            verdict = "scoped"
        elif args.strict and strength not in STRICT_PASSING:
            verdict = "weak"
        else:
            verdict = "ok"

        if verdict == "unverified" and entry["id"] in allow_unverified:
            allowed.add(entry["id"])
            verdict = "allowed"
        elif verdict == "scoped" and args.strict and entry["id"] in allow_scoped:
            allowed.add(entry["id"])
            verdict = "allowed"

        rows.append({
            "id": entry["id"],
            "strength": strength,
            "per_api": entry.get("per_api"),
            "vendors": vendors,
            "scope": scope,
            "uncovered": uncovered,
            "looks_like": entry["looks_like"],
            "note": entry["note"],
            "apis": entry["apis"],
            "verdict": verdict,
            "evidence": resolved,
        })

    # Vendor scope is information in a normal run and a failure under --strict:
    # the evidence is real, it just does not cover the fleet, and only --strict
    # is asking for fleet-wide coverage.
    failing_verdicts = {"stale", "unverified"}
    if args.strict:
        failing_verdicts |= {"weak", "scoped"}
    failing = [row for row in rows if row["verdict"] in failing_verdicts]
    exit_code = 1 if failing else 0

    width = max(len(row["id"]) for row in rows)
    scope_width = max(4, max(len(row["scope"]) for row in rows))
    print("visual_coverage: %s" % args.manifest)
    print("source root    : %s%s" % (source_root, "   [strict]" if args.strict else ""))
    if allowed:
        print("allowed        : %s" % ", ".join(sorted(allowed)))
    print("")
    print("  %-*s  %-14s  %8s  %-*s  %s"
          % (width, "id", "strength", "evidence", scope_width, "scope", "verdict"))
    print("  %s  %s  %s  %s  %s"
          % ("-" * width, "-" * 14, "-" * 8, "-" * scope_width, "-" * 9))
    for row in rows:
        print("  %-*s  %-14s  %8d  %-*s  %s"
              % (width, row["id"], row["strength"], len(row["evidence"]),
                 scope_width, row["scope"], row["verdict"]))
        for item in row["evidence"]:
            if not item["resolved"]:
                print("      STALE %s :: %s (%s)" % (item["file"], item["symbol"],
                                                    item.get("reason", "unresolved")))

    print("")
    print("By strength")
    for name in reversed(STRENGTHS):
        print("  %-14s %3d" % (name, by_strength[name]))

    # Three different kinds of gap, kept apart on purpose: "no evidence at all",
    # "evidence too weak to be a frame verdict" and "evidence that stops at one
    # vendor" call for different work and must not be added together.
    unverified = [row for row in rows if row["verdict"] == "unverified"]
    weak = [row for row in rows if row["verdict"] == "weak"]
    scoped = [row for row in rows if row["verdict"] == "scoped"]
    print("")
    print("No evidence at all (%d)" % len(unverified))
    for row in unverified:
        print("  %-*s  %s" % (width, row["id"], row["looks_like"]))
    if not unverified:
        print("  none")
    if args.strict:
        print("")
        print("Only weak evidence under --strict (%d): a few texels, not a frame" % len(weak))
        for row in weak:
            print("  %-*s  %s" % (width, row["id"], row["strength"]))
        if not weak:
            print("  none")
    print("")
    print("Verified on some vendors only (%d)" % len(scoped))
    for row in scoped:
        print("  %-*s  %-14s  no evidence on %s"
              % (width, row["id"], row["scope"], ", ".join(row["uncovered"])))
    if not scoped:
        print("  none")

    if stale:
        print("")
        print("%d stale citation(s): a file, a definition or a recorded line no longer matches."
              % stale)
    if extra:
        print("")
        print("entries outside the required list: %s" % ", ".join(extra))

    if args.json_out:
        write_json(args.json_out, {
            "manifest": args.manifest,
            "source_root": source_root,
            "strict": args.strict,
            "schema": SCHEMA,
            "allowed": sorted(allowed),
            "entries": rows,
            "summary": {
                "by_strength": by_strength,
                "no_evidence": [row["id"] for row in rows if row["verdict"] == "unverified"],
                "weak_only": [row["id"] for row in rows if row["verdict"] == "weak"],
                "scoped": [row["id"] for row in rows if row["verdict"] == "scoped"],
                "stale_citations": stale,
                "total": len(rows),
            },
            "exit_code": exit_code,
        })

    print("")
    print("verdict: %s" % ("clean" if exit_code == 0 else "FAILED"))
    return exit_code


if __name__ == "__main__":
    sys.exit(main())
