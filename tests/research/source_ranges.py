"""Inclusive line intervals shared by offline retrieval evaluations."""


def covered(spans, start, end):
    cursor = start
    for left, right in sorted(spans):
        if right < cursor:
            continue
        if left > cursor:
            return False
        cursor = right + 1
        if cursor > end:
            return True
    return False
