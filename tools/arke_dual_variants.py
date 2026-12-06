"""Specialize the LOD branches of the two pinned originals while retaining pack option directives.

Only functions whose bodies differ get a runtime dispatch. Keeping both complete bodies
also preserves declarations and partial if/else blocks that straddle a LOD directive.
"""
import re

_DIRECTIVE = re.compile(r"^\s*#\s*(if|ifdef|ifndef|elif|else|endif)\b(.*)")
_FUNCTION = re.compile(r"(?m)^([ \t]*)(?:const\s+)?(?:void|bool|int|uint|float|[biu]?vec[234]|mat[234]|[A-Z]\w*)\s+(\w+)\s*\(([^;{}#()]*)\)\s*\{")
_COMMENTS = re.compile(r"/\*[\s\S]*?\*/|//[^\n]*|^[ \t]*#[^\n]*(?:\\\n[^\n]*)*", re.M)


def _expression(op, arg, flags):
    if op == "ifdef" or op == "ifndef":
        if arg not in flags:
            return None
        return bool(flags[arg]) != (op == "ifndef")
    if not any(re.search(r"\b" + name + r"\b", arg) for name in flags):
        return None
    for name, value in flags.items():
        arg = re.sub(r"\bdefined\s*(?:\(\s*" + name + r"\s*\)|\s+" + name + r"\b)", str(int(value)), arg)
    terms = [term.strip() for term in arg.split("&&")]
    if len(terms) > 1 and "||" not in arg:
        if "0" in terms or "!1" in terms:
            return False
        terms = [term for term in terms if term not in ("1", "!0")]
        arg = " && ".join(terms) or "1"
    if arg in ("1", "!0"):
        return True
    if arg in ("0", "!1"):
        return False
    return arg


def specialize(source, flags):
    result, stack = [], []
    enabled = True
    for line in source.splitlines(keepends=True):
        m = _DIRECTIVE.match(line)
        if not m:
            if enabled:
                result.append(line)
            continue
        op, arg = m[1], m[2].split("//")[0].strip()
        if op in ("if", "ifdef", "ifndef"):
            choice = _expression(op, arg, flags)
            stack.append((enabled, choice))
            if isinstance(choice, bool):
                enabled = enabled and choice
            elif enabled:
                result.append(line if choice is None else "#if " + choice + "\n")
        elif op == "endif":
            enabled, choice = stack.pop()
            if enabled and not isinstance(choice, bool):
                result.append(line)
        elif op == "else":
            parent, choice = stack[-1]
            if isinstance(choice, bool):
                enabled = parent and not choice
            elif enabled:
                result.append(line)
        else:
            if isinstance(stack[-1][1], bool):
                raise ValueError("Unsupported elif following specialized condition: " + arg)
            if enabled:
                result.append(line)
    if stack:
        raise ValueError("Unbalanced shader conditionals")
    return "".join(result)


def functions(source):
    # Keep offsets into the real source even across block comments.
    masked = _COMMENTS.sub(lambda m: re.sub(r"[^\n]", " ", m[0]), source)
    result = {}
    for match in _FUNCTION.finditer(masked):
        start = match.end()
        # Pinned shaders use preprocessor alternatives for both the signature
        # and inner opening braces. Counting braces from mutually exclusive arms
        # would finish a body early (or splice a neighboring function).
        if re.match(r"\s*#else[^\n]*\n\s*\w+\s+" + match[2] + r"\s*\(", source[start:]):
            continue
        end_signature = re.match(r"[ \t]*\n[ \t]*#endif[^\n]*\n", source[start:])
        if end_signature:
            start += end_signature.end()
        end = None
        level = 1
        for brace in re.finditer(r"[{}]", masked[start:]):
            level += 1 if brace[0] == "{" else -1
            if level == 0:
                end = start + brace.start()
                break
        body = source[start:end]
        directives = re.findall(r"(?m)^[ \t]*#\s*(if(?:n?def)?|endif)\b", body)
        if end is None or sum(-1 if d == "endif" else 1 for d in directives):
            # Mutually exclusive opening braces in DepthOfField and DiffuseSpatialFilter.
            closing = re.search(r"(?m)^" + re.escape(match[1]) + r"\}[ \t]*(?:\n|$)", masked[start:])
            if not closing:
                raise ValueError("Unmatched shader function " + match[2])
            end = start + closing.start() + len(match[1])
        signature = (match[2], " ".join(match[3].split()))
        result.setdefault(signature, []).append((start, end))
    return result


def runtime_variants(source, names):
    native = specialize(source, dict.fromkeys(names, False))
    distant = specialize(source, dict.fromkeys(names, True))
    original = functions(native)
    enabled = functions(distant)
    edits = []
    for signature, spans in enabled.items():
        if signature not in original:
            continue  # New helper used exclusively by the LOD variant.
        old_spans = original[signature]
        if len(old_spans) != len(spans):
            raise ValueError("Ambiguous LOD function overload: " + str(signature))
        for (start, end), (old_start, old_end) in zip(spans, old_spans):
            a, b = distant[start:end], native[old_start:old_end]
            if a != b:
                edits.append((start, end, "\nif (hbActive()) {\n" + a + "\n} else {\n" + b + "\n}\n"))
    for start, end, replacement in reversed(sorted(edits)):
        distant = distant[:start] + replacement + distant[end:]
    return distant
