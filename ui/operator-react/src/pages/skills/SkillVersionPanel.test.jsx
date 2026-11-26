import { describe, expect, it } from "vitest";
import { renderToStaticMarkup } from "react-dom/server";
import { MemoryRouter } from "react-router";
import { PlaneSkillsPanel } from "../../components/PlaneSkillsPanel.jsx";
import { normalizeSkillVersion } from "../../skillsFactory.js";
import { SkillVersionPanel } from "./SkillVersionPanel.jsx";

const programVersion = normalizeSkillVersion({
  skillId: "csv-report",
  version: 3,
  kind: "program",
  usage: "## When to use\nCount rows.",
  extends: { skillId: "table-read", version: 2 },
  entrypoint: "skill:CsvReportSkill",
  effects: ["read"],
  limits: { timeout_ms: 30000 },
  inputSchema: { type: "object", required: ["path"] },
  package: { files: [{ path: "skill.py", sha256: "ab12", size: 2048 }], sha256: "cd34" },
  tests: { passed: false, total: 3, failed: 1, skipped: 0, report: "FAIL: test_empty" },
  review: {
    status: "draft",
    checks: [],
    problems: [{ check: "effects", path: "skill.py", line: 7, message: "network is not declared" }],
  },
});

function renderVersion(version, extra = {}) {
  return renderToStaticMarkup(
    <MemoryRouter>
      <SkillVersionPanel
        skill={{ id: "csv-report", current_version: 2 }}
        version={version}
        versionState={{ loading: false, error: "" }}
        packageView={{ version: 3, files: [], selectedPath: "", loading: false, error: "" }}
        reviewResult={null}
        busy={false}
        onApprove={() => {}}
        onRevoke={() => {}}
        onShowFile={() => {}}
        closePath="/skills?skill=csv-report"
        {...extra}
      />
    </MemoryRouter>,
  );
}

describe("SkillVersionPanel", () => {
  it("shows program fields, package files, tests and problems of a draft version", () => {
    const html = renderVersion(programVersion);
    expect(html).toContain("Approve");
    expect(html).not.toContain("Revoke");
    expect(html).toContain("table-read v2");
    expect(html).toContain("skill:CsvReportSkill");
    expect(html).toContain("skill.py");
    expect(html).toContain("2.0 KB");
    expect(html).toContain("Show file");
    expect(html).toContain("FAIL: test_empty");
    expect(html).toContain("network is not declared");
    expect(html).toContain("skill.py:7");
  });

  it("shows the selected package file and the rejected review result", () => {
    const html = renderVersion(programVersion, {
      packageView: {
        version: 3,
        files: [{ path: "skill.py", contentBase64: btoa("class CsvReportSkill: pass") }],
        selectedPath: "skill.py",
        loading: false,
        error: "",
      },
      reviewResult: { version: 3, status: "rejected", reason: "tests failed" },
    });
    expect(html).toContain("class CsvReportSkill: pass");
    expect(html).toContain("Version 3 was rejected: tests failed.");
  });

  it("offers revoke on an approved instructions version and hides program fields", () => {
    const html = renderVersion(
      normalizeSkillVersion({
        version: 2,
        kind: "instructions",
        usage: "Answer briefly.",
        matchTerms: ["login"],
        review: { status: "approved", checks: ["usage"] },
      }),
    );
    expect(html).toContain("Revoke");
    expect(html).not.toContain("Approve");
    expect(html).toContain("current");
    expect(html).toContain("login");
    expect(html).not.toContain("Package files");
  });
});

describe("PlaneSkillsPanel", () => {
  it("lists attached skills and offers only detached skills to attach", () => {
    const html = renderToStaticMarkup(
      <MemoryRouter>
        <PlaneSkillsPanel
          dialog={{
            open: true,
            planeName: "maglev",
            items: [
              {
                id: "csv-report",
                name: "CSV report",
                current_version: 2,
                blocked_reason: "parent revoked",
                current: { version: 2, kind: "program", review: { status: "approved" } },
                enabled: true,
                session_ids: ["s-1"],
                naim_links: [],
              },
            ],
            mode: "",
            form: null,
            busy: false,
            error: "",
          }}
          factoryItems={[
            { id: "csv-report", name: "CSV report", current_version: 2 },
            { id: "answer-style", name: "Answer style", current_version: 0 },
          ]}
          onRefresh={() => {}}
          onAttach={() => {}}
          onEdit={() => {}}
          onCancelEdit={() => {}}
          onFormChange={() => {}}
          onSave={() => {}}
          onToggle={() => {}}
          onDetach={() => {}}
        />
      </MemoryRouter>,
    );
    expect(html).toContain("Blocked: parent revoked");
    expect(html).toContain("program");
    expect(html).toContain("Detach");
    expect(html).toContain("Answer style (No group, no approved version)");
    expect(html).not.toContain("CSV report (No group");
    expect(html).not.toContain("Create skill");
  });
});
