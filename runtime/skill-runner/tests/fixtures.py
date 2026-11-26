"""Skill packages and helpers for the executor tests."""

from __future__ import annotations

import os
import shutil
import sys
import tempfile
import textwrap
import unittest
import zlib
from pathlib import Path

from naim_skill._operations import CTX_GROUPS
from naim_skill_runner import BubblewrapLauncher, SkillPackage
from naim_skill_runner.launchers import make_launcher
from naim_skill_runner.seccomp_filter import build_filter

TABLE_READ = '''
import csv
import io

from naim_skill import Skill


class TableSkill(Skill):
    """Reads one table and checks the required columns."""

    skill_id = "table-read"
    effects = frozenset({"read"})
    required_columns = ()

    def validate(self, args):
        if not args.get("grantId") or not args.get("path"):
            return "Нужны доступ к папке и путь к таблице."
        return None

    def execute(self, args, ctx):
        rows = self._rows(ctx.files.read_text(args["grantId"], args["path"]))
        if not rows:
            raise ValueError("Таблица пуста")
        missing = [c for c in self.required_columns if c not in rows[0]]
        if missing:
            raise ValueError("Нет столбцов: " + ", ".join(missing))
        return {"rows": rows, "source": args["path"]}

    def _rows(self, text):
        return list(csv.DictReader(io.StringIO(text)))
'''

CSV_REPORT = '''
from skills.table_read.skill import TableSkill


class CsvReportSkill(TableSkill):
    """Totals one amount column and gives two checked examples."""

    skill_id = "csv-report"
    required_columns = ("date", "amount")

    def execute(self, args, ctx):
        table = super().execute(args, ctx)
        rows = table["rows"]
        total = sum(float(row["amount"]) for row in rows)
        return {"total": total, "examples": rows[:2], "source": table["source"]}

    def summarize(self, data):
        return f"Итог {data['total']:.2f}, источник {data['source']}"
'''

CSV_REPORT_TEST = '''
import unittest

from naim_skill.testing import context_for
from skills.csv_report.skill import CsvReportSkill


class CsvReportTests(unittest.TestCase):
    def test_total(self):
        ctx = context_for(CsvReportSkill, files={
            "g": {"sales.csv": "date,amount\\n2026-01-01,2.5\\n2026-01-02,4\\n"}})
        result = CsvReportSkill().run({"grantId": "g", "path": "sales.csv"}, ctx)
        self.assertEqual(result.status, "ok")
        self.assertEqual(result.data["total"], 6.5)

    def test_question_without_path(self):
        result = CsvReportSkill().run({"grantId": "g"}, context_for(CsvReportSkill))
        self.assertEqual(result.status, "needs_input")
'''

CSV_INPUT = {"type": "object", "required": ["grantId", "path"],
             "properties": {"grantId": {"type": "string"},
                            "path": {"type": "string"}}}
CSV_OUTPUT = {"type": "object", "required": ["total", "examples", "source"],
              "properties": {"total": {"type": "number"},
                             "examples": {"type": "array"},
                             "source": {"type": "string"}}}

PDF_TEXT = '''
import io

from pypdf import PdfReader

from naim_skill import Skill


class PdfTextSkill(Skill):
    """Reads one PDF file and extracts the text of each page."""

    skill_id = "pdf-text"
    effects = frozenset({"read"})

    def validate(self, args):
        if not args.get("grantId") or not args.get("path"):
            return "Нужны доступ к папке и путь к PDF."
        return None

    def execute(self, args, ctx):
        ctx.progress("Читаю PDF", 10)
        reader = PdfReader(io.BytesIO(ctx.files.read_bytes(args["grantId"],
                                                           args["path"])))
        pages = [page.extract_text() or "" for page in reader.pages]
        ctx.progress("Текст извлечён", 60)
        return {"pages": pages, "source": args["path"]}
'''

PDF_WORD_COUNT = '''
import re

from skills.pdf_text.skill import PdfTextSkill


class PdfWordCountSkill(PdfTextSkill):
    """Counts one word in the text of a PDF file."""

    skill_id = "pdf-word-count"

    def validate(self, args):
        return super().validate(args) or (
            None if args.get("word") else "Какое слово посчитать?")

    def execute(self, args, ctx):
        text = super().execute(args, ctx)
        word = re.compile(r"\\b" + re.escape(args["word"]) + r"\\b",
                          re.IGNORECASE)
        counts = [len(word.findall(page)) for page in text["pages"]]
        return {"count": sum(counts),
                "pages": [index + 1 for index, count in enumerate(counts)
                          if count],
                "source": text["source"]}

    def summarize(self, data):
        return f"{data['count']} раз"
'''

PDF_INPUT = {"type": "object", "required": ["grantId", "path", "word"],
             "properties": {"grantId": {"type": "string"},
                            "path": {"type": "string"},
                            "word": {"type": "string"}}}
PDF_OUTPUT = {"type": "object", "required": ["count", "pages", "source"],
              "properties": {"count": {"type": "integer"},
                             "pages": {"type": "array"},
                             "source": {"type": "string"}}}

ANY_INPUT = {"type": "object"}
ANY_OUTPUT = {"type": "object"}


def single_skill(skill_id: str, body: str,
                 effects: tuple[str, ...] = ("none",),
                 class_name: str = "TestSkill") -> str:
    """Return the source of a skill that inherits `Skill` directly."""
    declared = ", ".join(repr(effect) for effect in sorted(effects))
    return (
        "from naim_skill import Skill, ContextError\n\n\n"
        f"class {class_name}(Skill):\n"
        f"    skill_id = {skill_id!r}\n"
        f"    effects = frozenset({{{declared}}})\n\n"
        "    def execute(self, args, ctx):\n"
        + textwrap.indent(textwrap.dedent(body).strip("\n"), " " * 8) + "\n")


def minimal_pdf(pages: list[str]) -> bytes:
    """Return a small valid PDF with one line of text on each page."""
    objects = ["<< /Type /Catalog /Pages 2 0 R >>", "",
               "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"]
    kids = []
    for text in pages:
        content = f"BT /F1 12 Tf 72 720 Td ({text}) Tj ET".encode("latin-1")
        stream = zlib.compress(content)
        objects.append(f"<< /Length {len(stream)} /Filter /FlateDecode >>\n"
                       "stream\n" + stream.decode("latin-1") + "\nendstream")
        objects.append(f"<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] "
                       f"/Contents {len(objects)} 0 R "
                       "/Resources << /Font << /F1 3 0 R >> >> >>")
        kids.append(f"{len(objects)} 0 R")
    objects[1] = (f"<< /Type /Pages /Kids [{' '.join(kids)}] "
                  f"/Count {len(kids)} >>")
    output = bytearray(b"%PDF-1.4\n")
    offsets = []
    for number, body in enumerate(objects, start=1):
        offsets.append(len(output))
        output += f"{number} 0 obj\n{body}\nendobj\n".encode("latin-1")
    xref = len(output)
    output += f"xref\n0 {len(objects) + 1}\n0000000000 65535 f \n".encode()
    for offset in offsets:
        output += f"{offset:010d} 00000 n \n".encode()
    output += (f"trailer\n<< /Size {len(objects) + 1} /Root 1 0 R >>\n"
               f"startxref\n{xref}\n%%EOF\n").encode()
    return bytes(output)


def launcher_name() -> str:
    """The launcher of the executor tests: NAIM_SKILL_LAUNCHER, else the
    sandbox of this platform when it is available, else `none`."""
    name = os.environ.get("NAIM_SKILL_LAUNCHER", "")
    if name:
        return name
    if sys.platform == "darwin" and Path("/usr/bin/sandbox-exec").is_file():
        return "seatbelt"
    return "bubblewrap" if shutil.which("bwrap") else "none"


def seccomp_filter() -> bytes | None:
    """The seccomp filter of this host, or None without libseccomp."""
    try:
        return build_filter()
    except Exception:  # No system Python with libseccomp bindings.
        return None


def launcher():
    if launcher_name() == "bubblewrap":
        # The executor tests also run on hosts without libseccomp.
        return BubblewrapLauncher(seccomp_filter=seccomp_filter())
    return make_launcher(launcher_name(), helper=Path(helper)
                         if (helper := os.environ.get(
                             "NAIM_SKILL_SANDBOX_HELPER")) else None)


class PackageTestCase(unittest.TestCase):
    """Creates skill package folders in a temporary folder."""

    def setUp(self) -> None:
        self._folder = tempfile.TemporaryDirectory(prefix="naim-skill-test-")
        self.root = Path(self._folder.name)
        self.addCleanup(self._folder.cleanup)

    def package(self, skill_id: str, files: dict[str, str | bytes],
                version: int = 1, effects: tuple[str, ...] = ("none",),
                entrypoint: str = "skill:TestSkill",
                ctx_groups: frozenset[str] = CTX_GROUPS) -> SkillPackage:
        directory = self.root / f"{skill_id}-{version}"
        shutil.rmtree(directory, ignore_errors=True)
        for name, content in files.items():
            path = directory / name
            path.parent.mkdir(parents=True, exist_ok=True)
            if isinstance(content, bytes):
                path.write_bytes(content)
            else:
                path.write_text(textwrap.dedent(content).lstrip("\n"),
                                encoding="utf-8")
        directory.mkdir(parents=True, exist_ok=True)
        return SkillPackage(skill_id, version, entrypoint, frozenset(effects),
                            directory, frozenset(ctx_groups))

    def csv_chain(self) -> list[SkillPackage]:
        table = self.package("table-read", {"skill.py": TABLE_READ},
                             version=2, effects=("read",),
                             entrypoint="skill:TableSkill",
                             ctx_groups=frozenset({"files"}))
        report = self.package("csv-report", {
            "skill.py": CSV_REPORT,
            "tests/test_skill.py": CSV_REPORT_TEST},
            version=3, effects=("read",), entrypoint="skill:CsvReportSkill",
            ctx_groups=frozenset({"files"}))
        return [table, report]

    def pdf_chain(self) -> list[SkillPackage]:
        text = self.package("pdf-text", {"skill.py": PDF_TEXT},
                            effects=("read",), entrypoint="skill:PdfTextSkill",
                            ctx_groups=frozenset({"files"}))
        count = self.package("pdf-word-count", {"skill.py": PDF_WORD_COUNT},
                             effects=("read",),
                             entrypoint="skill:PdfWordCountSkill",
                             ctx_groups=frozenset({"files"}))
        return [text, count]
