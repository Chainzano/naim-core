"""Static checks of a program skill package.

The checks run before tests and before publication. They are the first
barrier: they reject code that the contract forbids and code that makes a
replay of a call take another path. The sandbox is the second barrier. It is
built on the assumption that these checks can be bypassed.
"""

from __future__ import annotations

import ast
import re
from dataclasses import dataclass
from pathlib import Path

from naim_skill._operations import CTX_GROUPS

PACKAGE_LIMIT = 1024 * 1024
SKILL_ID = re.compile(r"^[a-z][a-z0-9-]{0,63}$")
ENTRYPOINT = re.compile(r"^([A-Za-z_][A-Za-z0-9_]*):([A-Za-z_][A-Za-z0-9_]*)$")

# `operator` is not in the list: attrgetter and methodcaller read attributes
# by a name in a string, which hides private attributes from these checks.
STANDARD_MODULES = frozenset({
    "__future__", "abc", "base64", "bisect", "calendar", "collections", "copy",
    "csv", "dataclasses", "datetime", "decimal", "difflib", "enum",
    "fractions", "functools", "hashlib", "heapq", "html", "io", "itertools",
    "json", "math", "numbers", "re", "statistics", "string", "struct",
    "textwrap", "typing", "unicodedata", "zlib", "zoneinfo",
})
# The pinned library set `naim-skill-libs-2026.11` (import names).
LIBRARY_MODULES = frozenset({
    "dateutil", "docx", "jsonschema", "numpy", "openpyxl", "pandas",
    "pydantic", "pypdf",
})
TEST_MODULES = frozenset({"unittest"})

FORBIDDEN_CALLS = frozenset({
    "__import__", "breakpoint", "compile", "delattr", "eval", "exec", "exit",
    "getattr", "globals", "help", "id", "input", "locals", "open", "quit",
    "setattr", "vars",
})
ALLOWED_DUNDERS = frozenset({"__init__", "__name__", "__post_init__"})
# Receivers whose private attributes belong to the skill itself.
OWN_RECEIVERS = frozenset({"self", "cls"})
# Values that differ between two runs of the same call. A replay from the
# call journal must take the same path, so a skill gets them through ctx.
CLOCK_ATTRIBUTES = frozenset({"now", "today", "utcnow"})
CLOCK_WORDS = frozenset({"now", "today", "utcnow"})
NONDETERMINISTIC = ("numpy.random",)


@dataclass(frozen=True)
class Problem:
    check: str
    path: str
    line: int
    message: str

    def to_json(self) -> dict[str, object]:
        return {"check": self.check, "path": self.path, "line": self.line,
                "message": self.message}


def module_name(skill_id: str) -> str:
    """Return the import name of a skill: `csv-report` gives `csv_report`."""
    return skill_id.replace("-", "_")


def _is_dunder(name: str) -> bool:
    return name.startswith("__") and name.endswith("__")


def _own_receiver(node: ast.AST) -> bool:
    if isinstance(node, ast.Name):
        return node.id in OWN_RECEIVERS
    return (isinstance(node, ast.Call) and isinstance(node.func, ast.Name)
            and node.func.id == "super")


class _ModuleChecker(ast.NodeVisitor):
    def __init__(self, path: str, allowed_skills: frozenset[str],
                 test_file: bool, depth: int,
                 ctx_groups: frozenset[str]) -> None:
        self.path = path
        self.allowed_skills = allowed_skills
        self.test_file = test_file
        self.depth = depth
        self.ctx_groups = ctx_groups
        self.aliases: dict[str, str] = {}
        self.problems: list[Problem] = []

    def problem(self, check: str, node: ast.AST, message: str) -> None:
        self.problems.append(
            Problem(check, self.path, getattr(node, "lineno", 0), message))

    def allowed_module(self, name: str, node: ast.AST) -> bool:
        parts = name.split(".")
        top = parts[0]
        if top in STANDARD_MODULES or top in LIBRARY_MODULES:
            return True
        if top in TEST_MODULES and self.test_file:
            return True
        if top == "naim_skill":
            if len(parts) > 1 and parts[1].startswith("_"):
                self.problem("imports", node, f"{name} is not public")
                return False
            if len(parts) > 1 and parts[1] == "testing" and not self.test_file:
                self.problem("imports", node,
                             "naim_skill.testing is only for skill tests")
                return False
            return True
        if top == "skills":
            # `from skills import x` is checked again with the full name.
            if len(parts) == 1 or parts[1] in self.allowed_skills:
                return True
            allowed = ", ".join(f"skills.{item}"
                                for item in sorted(self.allowed_skills))
            self.problem("imports", node,
                         f"{name} is not this skill or its parent; "
                         f"import from {allowed}")
            return False
        self.problem("imports", node, f"The module {name} is not allowed")
        return False

    def visit_Import(self, node: ast.Import) -> None:
        for alias in node.names:
            if self.allowed_module(alias.name, node):
                if alias.asname:
                    self.aliases[alias.asname] = alias.name
                else:
                    top = alias.name.split(".")[0]
                    self.aliases[top] = top

    def visit_ImportFrom(self, node: ast.ImportFrom) -> None:
        if node.level:
            if node.level > self.depth + 1:
                self.problem("imports", node,
                             "A relative import leaves the skill package")
            return
        module = node.module or ""
        if not self.allowed_module(module, node):
            return
        for alias in node.names:
            if alias.name == "*":
                self.problem("imports", node, "Star imports are not allowed")
                continue
            if alias.name.startswith("_"):
                self.problem("imports", node, f"{alias.name} is not public")
                continue
            name = f"{module}.{alias.name}"
            # `from skills import x` and `from naim_skill import x` name a
            # module, so the module rules apply to the full name.
            if module in ("naim_skill", "skills") and \
                    not self.allowed_module(name, node):
                continue
            self.aliases[alias.asname or alias.name] = name

    def dotted(self, node: ast.AST) -> str | None:
        """Return the imported name that an expression refers to."""
        if isinstance(node, ast.Name):
            return self.aliases.get(node.id)
        if isinstance(node, ast.Attribute):
            base = self.dotted(node.value)
            return f"{base}.{node.attr}" if base else None
        return None

    def nondeterministic(self, node: ast.AST, name: str | None) -> None:
        if name and any(name == item or name.startswith(item + ".")
                        for item in NONDETERMINISTIC):
            self.problem("determinism", node,
                         f"{name} differs between runs; use ctx.random()")

    def visit_Attribute(self, node: ast.Attribute) -> None:
        attribute = node.attr
        if _is_dunder(attribute):
            if attribute not in ALLOWED_DUNDERS:
                self.problem("attributes", node,
                             f"The attribute {attribute} is not allowed")
        elif attribute.startswith("_") and not _own_receiver(node.value):
            self.problem("attributes", node,
                         f"{attribute} is private to its object")
        if attribute in CLOCK_ATTRIBUTES and not (
                attribute == "now" and isinstance(node.value, ast.Name)
                and node.value.id == "ctx"):
            self.problem("determinism", node,
                         f".{attribute} differs between runs; use ctx.now()")
        # `ctx.files` and the other groups need the group in ctxGroups. The
        # executor refuses an undeclared group at run time too.
        if (attribute in CTX_GROUPS and attribute not in self.ctx_groups
                and not self.test_file and isinstance(node.value, ast.Name)
                and node.value.id == "ctx"):
            self.problem("ctx_groups", node,
                         f"ctx.{attribute} needs '{attribute}' in ctxGroups")
        self.nondeterministic(node, self.dotted(node))
        self.generic_visit(node)

    def visit_Name(self, node: ast.Name) -> None:
        if node.id in FORBIDDEN_CALLS:
            self.problem("calls", node, f"{node.id} is not allowed")
        elif _is_dunder(node.id) and node.id not in ALLOWED_DUNDERS:
            self.problem("attributes", node, f"{node.id} is not allowed")
        self.nondeterministic(node, self.aliases.get(node.id))

    def visit_Call(self, node: ast.Call) -> None:
        name = self.dotted(node.func) or ""
        if name.split(".")[0] in ("pandas", "numpy"):
            values = [*node.args, *(keyword.value for keyword in node.keywords)]
            for value in values:
                if (isinstance(value, ast.Constant)
                        and isinstance(value.value, str)
                        and value.value.strip().casefold() in CLOCK_WORDS):
                    self.problem("determinism", node,
                                 f"{name}({value.value!r}) differs between "
                                 "runs; use ctx.now()")
        self.generic_visit(node)

    def changes_import(self, target: ast.AST) -> None:
        while isinstance(target, (ast.Attribute, ast.Subscript)):
            if self.dotted(target.value):
                self.problem("attributes", target,
                             "A skill must not change imported modules or "
                             "classes")
                return
            target = target.value

    def visit_Assign(self, node: ast.Assign) -> None:
        for target in node.targets:
            self.changes_import(target)
        self.generic_visit(node)

    def visit_AugAssign(self, node: ast.AugAssign) -> None:
        self.changes_import(node.target)
        self.generic_visit(node)

    def visit_AnnAssign(self, node: ast.AnnAssign) -> None:
        self.changes_import(node.target)
        self.generic_visit(node)

    def visit_Delete(self, node: ast.Delete) -> None:
        for target in node.targets:
            self.changes_import(target)
        self.generic_visit(node)

    def visit_Global(self, node: ast.Global) -> None:
        self.problem("calls", node, "global is not allowed; a skill has no state")


def _check_entrypoint(tree: ast.Module, class_name: str, path: str,
                      problems: list[Problem]) -> None:
    classes = [node for node in tree.body
               if isinstance(node, ast.ClassDef) and node.name == class_name]
    if not classes:
        problems.append(Problem("hierarchy", path, 0,
                                f"The class {class_name} is not in {path}"))
        return
    skill = classes[0]
    if len(skill.bases) != 1 or skill.keywords:
        problems.append(Problem("hierarchy", path, skill.lineno,
                                f"{class_name} must have exactly one base"))
    for node in skill.body:
        if isinstance(node, (ast.FunctionDef, ast.AsyncFunctionDef)) \
                and node.name == "run":
            problems.append(Problem("hierarchy", path, node.lineno,
                                    "A skill must not override run"))


def check_package(directory: Path, skill_id: str, entrypoint: str,
                  ancestors: tuple[str, ...] = (),
                  ctx_groups: frozenset[str] = frozenset()) -> list[Problem]:
    """Check one skill package. Return the problems; empty means passed.

    `ancestors` are the skill ids of the parent chain, nearest parent first.
    `ctx_groups` are the context groups that the version declares.
    """
    problems: list[Problem] = []
    unknown = ctx_groups - CTX_GROUPS
    if unknown:
        problems.append(Problem("ctx_groups", "", 0, "Unknown ctxGroups: "
                                + ", ".join(sorted(unknown))))
    if not SKILL_ID.match(skill_id):
        problems.append(Problem("package", "", 0, f"Invalid skill id {skill_id}"))
    match = ENTRYPOINT.match(entrypoint)
    if not match:
        problems.append(Problem("package", "", 0,
                                f"Invalid entrypoint {entrypoint}"))
    if len(ancestors) > 3:
        problems.append(Problem("hierarchy", "", 0,
                                "The hierarchy is deeper than 4 levels"))
    if skill_id in ancestors or len(set(ancestors)) != len(ancestors):
        problems.append(Problem("hierarchy", "", 0, "The hierarchy has a cycle"))
    allowed_skills = frozenset(module_name(item)
                               for item in (skill_id, *ancestors))
    root = directory.resolve()
    total = 0
    sources: dict[str, Path] = {}
    for path in sorted(directory.rglob("*")):
        relative = path.relative_to(directory).as_posix()
        if path.is_symlink() or not (path.is_file() or path.is_dir()):
            problems.append(Problem("package", relative, 0,
                                    "Only plain files and folders are allowed"))
            continue
        if not path.resolve().is_relative_to(root):
            problems.append(Problem("package", relative, 0,
                                    "The file is outside the package"))
            continue
        if path.is_file():
            total += path.stat().st_size
            if path.suffix == ".py":
                sources[relative] = path
    if total > PACKAGE_LIMIT:
        problems.append(Problem("package", "", 0,
                                f"The package is {total} bytes; the limit is "
                                f"{PACKAGE_LIMIT}"))
    for relative, path in sources.items():
        try:
            tree = ast.parse(path.read_text(encoding="utf-8"), relative)
        except (SyntaxError, UnicodeDecodeError, ValueError,
                RecursionError) as error:
            problems.append(Problem("syntax", relative,
                                    getattr(error, "lineno", 0) or 0,
                                    str(error)))
            continue
        test_file = relative.split("/")[0] == "tests"
        checker = _ModuleChecker(relative, allowed_skills, test_file,
                                 relative.count("/"), ctx_groups)
        try:
            checker.visit(tree)
        except RecursionError:
            problems.append(Problem("syntax", relative, 0,
                                    "The code is nested too deeply"))
        problems.extend(checker.problems)
        if match and relative == f"{match.group(1)}.py":
            _check_entrypoint(tree, match.group(2), relative, problems)
    if match and f"{match.group(1)}.py" not in sources:
        problems.append(Problem("package", f"{match.group(1)}.py", 0,
                                "The entrypoint module is missing"))
    return problems
