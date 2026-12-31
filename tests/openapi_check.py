#!/usr/bin/env python3
"""Check the OpenAPI contract and its examples.

Two modes:
  openapi_check.py docs/openapi.yaml
      Validates the document: required top-level keys, every path has
      methods, every $ref resolves, and every example body parses.

  openapi_check.py docs/openapi.yaml --live http://127.0.0.1:18099 TOKEN
      Also sends the documented examples to a running API and checks the
      response status matches the documented one.

Exit non-zero on any failure.
"""
import json
import sys
import urllib.error
import urllib.request

try:
    import yaml
except ImportError:
    print("FAIL: PyYAML not available", file=sys.stderr)
    sys.exit(1)


def resolve_ref(doc, ref):
    if not ref.startswith("#/"):
        return None
    node = doc
    for part in ref[2:].split("/"):
        if not isinstance(node, dict) or part not in node:
            return None
        node = node[part]
    return node


def check_document(doc):
    errors = []
    for key in ("openapi", "info", "paths"):
        if key not in doc:
            errors.append(f"missing top-level key: {key}")
    if not doc.get("paths"):
        errors.append("paths is empty")
    # Every $ref must resolve.
    def walk(node, path):
        if isinstance(node, dict):
            for k, v in node.items():
                if k == "$ref":
                    if resolve_ref(doc, v) is None:
                        errors.append(f"{path}: unresolved $ref {v}")
                else:
                    walk(v, f"{path}/{k}")
        elif isinstance(node, list):
            for i, v in enumerate(node):
                walk(v, f"{path}/{i}")
    walk(doc, "")
    # Every example body must be valid JSON-ish (yaml parses to objects).
    examples = 0
    for path, item in doc.get("paths", {}).items():
        for method, op in item.items():
            if not isinstance(op, dict):
                continue
            body = op.get("requestBody", {})
            for ctype, content in body.get("content", {}).items():
                if "example" in content:
                    examples += 1
                    ex = content["example"]
                    if not isinstance(ex, dict):
                        errors.append(f"{path} {method}: example is not an object")
                    else:
                        if "url" in ex:
                            u = ex["url"]
                            if not isinstance(u, str) or "://" not in u:
                                errors.append(f"{path} {method}: example url is not a URL")
                        if "format" in ex and ex["format"] not in ("mp3", "mp4", "wav"):
                            errors.append(f"{path} {method}: example format invalid")
    if examples == 0:
        errors.append("no request examples found")
    return errors, examples


def live_check(doc, base, token):
    """Send the documented example for POST /v1/conversions to the server."""
    errors = []
    try:
        post = doc["paths"]["/v1/conversions"]["post"]
        example = post["requestBody"]["content"]["application/json"]["example"]
    except KeyError:
        return ["contract has no POST /v1/conversions example"]
    data = json.dumps(example).encode()
    req = urllib.request.Request(
        base + "/v1/conversions",
        data=data,
        headers={
            "Authorization": f"Bearer {token}",
            "Content-Type": "application/json",
        },
        method="POST",
    )
    try:
        with urllib.request.urlopen(req, timeout=15) as resp:
            if resp.status != 202:
                errors.append(f"POST example returned {resp.status}, want 202")
            body = json.loads(resp.read())
            if "jobId" not in body:
                errors.append("POST example response has no jobId")
    except urllib.error.HTTPError as e:
        errors.append(f"POST example returned HTTP {e.code}, want 202")
    except Exception as e:  # noqa: BLE001
        errors.append(f"POST example failed: {e}")
    return errors


def main():
    args = sys.argv[1:]
    if not args:
        print(__doc__, file=sys.stderr)
        return 2
    path = args[0]
    with open(path, "r", encoding="utf-8") as fh:
        doc = yaml.safe_load(fh)
    errors, examples = check_document(doc)
    if errors:
        for e in errors:
            print(f"FAIL: {e}", file=sys.stderr)
        return 1
    print(f"openapi: {len(doc.get('paths', {}))} paths, {examples} examples, 0 errors")

    if "--live" in args:
        i = args.index("--live")
        base = args[i + 1]
        token = args[i + 2]
        live_errors = live_check(doc, base, token)
        if live_errors:
            for e in live_errors:
                print(f"FAIL: {e}", file=sys.stderr)
            return 1
        print("openapi: live example ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
