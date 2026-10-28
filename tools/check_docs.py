#!/usr/bin/env python3
"""Checks whether code and tools are completely documented.

Usage::

    python3 tools/check_docs.py [-v]

Rules (DOCUMENTATION.md, section "Conventions in the code"):

Python (tools/*.py)
    Every module, every class and every function has a docstring. If a
    function has parameters, the docstring names them under ``Args:``;
    if it returns a value, ``Returns:`` describes it.

C (common/, source/, transit/, sink/)
    Every file starts with a Doxygen block with ``@file``. Every
    function, every function-like macro and every ``typedef`` has a
    Doxygen comment (``/** ... */``) with ``@brief``. Functions declared
    in a header are documented there, not at the definition; ``static``
    functions at the definition.

Doxygen (if installed)
    In addition, Doxygen runs with the project's Doxyfile; every warning
    counts as a finding. Doxygen is stricter: it also demands comments on
    constants, file-scope variables and struct fields.

Returns exit code 1 if something is missing.
"""

import ast
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from cubelog import ROOT  # noqa: E402

C_DIRS = ["common", "source", "transit", "sink"]

# Start of a function definition or declaration in column 0.
C_FUNCTION = re.compile(
    r"^(?:static\s+)?(?:inline\s+)?(?:const\s+)?"
    r"(?:void|bool|int|uint|uint8_t|uint16_t|uint32_t|uint64_t|int32_t|"
    r"char|float|double|PIO|[a-z_]+_t)\s*\*?\s*"
    r"([a-z_][a-z0-9_]*)\s*\(")
C_MACRO = re.compile(r"^#define\s+([A-Z_][A-Z0-9_]*)\(")
C_TYPEDEF = re.compile(r"^typedef\b")


# ------------------------------------------------------------
# Python
# ------------------------------------------------------------

def _returns_value(fn):
    """Checks whether a function returns a value anywhere.

    Nested functions do not count.

    Args:
        fn: Node ``ast.FunctionDef``.

    Returns:
        True if a ``return <expression>`` occurs.
    """
    stack = list(fn.body)
    while stack:
        n = stack.pop()
        if isinstance(n, (ast.FunctionDef, ast.AsyncFunctionDef,
                          ast.Lambda, ast.ClassDef)):
            continue
        if isinstance(n, ast.Return) and n.value is not None:
            if not (isinstance(n.value, ast.Constant) and n.value.value is None):
                return True
        stack.extend(ast.iter_child_nodes(n))
    return False


def check_python(file):
    """Checks a Python file.

    Args:
        file: Path of the file.

    Returns:
        List of findings as text, empty if everything is documented.
    """
    findings = []
    tree = ast.parse(file.read_text())
    if not ast.get_docstring(tree):
        findings.append(f"{file}: module without docstring")
    for n in ast.walk(tree):
        if not isinstance(n, (ast.FunctionDef, ast.ClassDef)):
            continue
        where = f"{file}:{n.lineno} {n.name}"
        doc = ast.get_docstring(n)
        if not doc:
            findings.append(f"{where}: without docstring")
            continue
        if isinstance(n, ast.FunctionDef):
            params = [a.arg for a in n.args.args + n.args.kwonlyargs
                      if a.arg not in ("self", "cls")]
            if n.args.vararg:
                params.append(n.args.vararg.arg)
            if params and "Args:" not in doc:
                findings.append(f"{where}: parameters without section Args:")
            if _returns_value(n) and "Returns:" not in doc:
                findings.append(f"{where}: return value without section Returns:")
    return findings


# ------------------------------------------------------------
# C
# ------------------------------------------------------------

def _comment_before(lines, i):
    """Finds the comment block directly before line i.

    Args:
        lines: Lines of the file.
        i: Index of the line with the declaration.

    Returns:
        Text of the comment block, or None if none is directly before it
        (empty lines in between count as a gap).
    """
    j = i - 1
    if j < 0 or not lines[j].rstrip().endswith("*/"):
        return None
    while j >= 0 and "/*" not in lines[j]:
        j -= 1
    return "\n".join(lines[j:i]) if j >= 0 else None


def _is_doxygen(block):
    """Checks whether a comment block is a Doxygen comment with @brief.

    Args:
        block: Text of the comment block or None.

    Returns:
        True if the block starts with ``/**`` and contains ``@brief``.
    """
    return bool(block) and block.lstrip().startswith("/**") and "@brief" in block


def _header_declarations():
    """Collects the names of all functions declared in a header.

    Returns:
        Set of function names.
    """
    names = set()
    for d in C_DIRS:
        for h in (ROOT / d).glob("*.h"):
            for z in h.read_text().splitlines():
                m = C_FUNCTION.match(z)
                if m and z.rstrip().endswith(";"):
                    names.add(m.group(1))
    return names


def check_c(file, declared):
    """Checks a C file or header.

    Args:
        file: Path of the file.
        declared: Function names with a prototype in a header.

    Returns:
        List of findings as text, empty if everything is documented.
    """
    findings = []
    lines = file.read_text().splitlines()
    if "@file" not in "\n".join(lines[:40]):
        findings.append(f"{file}: without @file block at the start")
    for i, z in enumerate(lines):
        m = C_FUNCTION.match(z)
        if m:
            name = m.group(1)
            if name == "main":
                continue
            prototype = z.rstrip().endswith(";")
            if (file.suffix == ".c" and not prototype and
                    not z.startswith("static") and name in declared):
                continue        # documented in the header
            if not _is_doxygen(_comment_before(lines, i)):
                findings.append(f"{file}:{i + 1} {name}: without Doxygen comment")
            continue
        m = C_MACRO.match(z)
        if m and file.suffix == ".h":
            # A group of consecutive macros shares one comment
            # (e.g. LINK_DATA .. LINK_READY).
            if i > 0 and C_MACRO.match(lines[i - 1]):
                continue
            if not _is_doxygen(_comment_before(lines, i)):
                findings.append(f"{file}:{i + 1} {m.group(1)}: macro without "
                                f"Doxygen comment")
            continue
        if C_TYPEDEF.match(z):
            if not _is_doxygen(_comment_before(lines, i)):
                findings.append(f"{file}:{i + 1} typedef without Doxygen comment")
    return findings


# Notices from Doxygen itself, not gaps in the code (e.g. about the
# completeness of a translation of its user interface).
DOXYGEN_NOTICES = ("The selected output language",)


def check_doxygen():
    """Run Doxygen with the project's Doxyfile.

    Creates nothing in the project: the output goes to a temporary
    directory. HTML stays on -- without HTML Doxygen 1.9.8 wrongly
    reports missing parameter descriptions.

    Returns:
        List of findings (Doxygen warnings); empty if everything is
        documented or Doxygen is missing.
    """
    if not shutil.which("doxygen"):
        return []
    with tempfile.TemporaryDirectory() as tmp:
        log = Path(tmp) / "warnings.log"
        config = (ROOT / "Doxyfile").read_text() + (
            f"\nOUTPUT_DIRECTORY = {tmp}\nWARN_LOGFILE = {log}\n"
            "GENERATE_XML = NO\nQUIET = YES\n")
        subprocess.run(["doxygen", "-"], input=config, text=True, cwd=ROOT,
                       capture_output=True)
        lines = log.read_text().splitlines() if log.exists() else []
    return [f"Doxygen: {z}" for z in lines
            if "warning" in z and not any(h in z for h in DOXYGEN_NOTICES)]


def main():
    """Checks all files and prints the findings.

    Returns:
        0 if everything is documented, otherwise 1.
    """
    verbose = "-v" in sys.argv[1:]
    findings = []
    for file in sorted((ROOT / "tools").glob("*.py")):
        findings += check_python(file)
    declared = _header_declarations()
    for d in C_DIRS:
        for file in sorted((ROOT / d).glob("*.[ch]")):
            findings += check_c(file, declared)
    findings += check_doxygen()

    for f in findings:
        print(f.replace(str(ROOT) + "/", ""))
    if findings:
        print(f"\n{len(findings)} place(s) without complete documentation.")
        return 1
    if verbose:
        print("Everything documented" + ("." if shutil.which("doxygen") else
                                         " (Doxygen not installed, not checked)."))
    return 0


if __name__ == "__main__":
    sys.exit(main())
