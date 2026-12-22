"""Read a pinned conformance baseline and compare complete case outcomes."""

import json


def unique_keys(pairs):
    result = {}
    for key, value in pairs:
        if key in result:
            raise ValueError(f"duplicate baseline key: {key}")
        result[key] = value
    return result


def read_baseline(path, revision):
    baseline = json.loads(path.read_text(), object_pairs_hook=unique_keys)
    if baseline["version"] != 1 or baseline["revision"] != revision:
        raise ValueError(f"baseline version or corpus revision mismatch: {path}")
    return baseline


def check_outcomes(expected, actual):
    changes = []
    for case in sorted(expected.keys() | actual.keys()):
        want = expected.get(case)
        got = actual.get(case)
        if want != got:
            changes.append((case, want, got))

    if changes:
        print(f"Baseline differences ({len(changes)}; showing up to 30):")
        for case, want, got in changes[:30]:
            print(f"  {case}: expected {want or 'untracked'}, got {got or 'missing'}")
        return False

    print(f"Baseline matched all {len(expected)} cases")
    return True
