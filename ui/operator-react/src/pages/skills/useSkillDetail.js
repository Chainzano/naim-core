import { useCallback, useEffect, useRef, useState } from "react";
import { fetchJson, skillsFactorySkillPath } from "../../app/api.js";
import { useFeedback } from "../../app/feedback.jsx";
import { useOperator } from "../../app/OperatorContext.jsx";
import {
  buildEmptyInstructionsVersionForm,
  buildFactorySkillMetadataForm,
  buildFactorySkillMetadataPayload,
  buildInstructionsVersionPayload,
  normalizeSkillVersion,
  parseSkillDetail,
  reviewedSkillVersion,
} from "../../skillsFactory.js";

const EMPTY_DETAIL = { skill: null, versions: [], planeNames: [] };
const EMPTY_PACKAGE = { version: 0, files: [], selectedPath: "", loading: false, error: "" };

// Data and actions of one Skills Factory skill and of its selected version.
export function useSkillDetail(skillId, versionNumber, { onOpenVersion }) {
  const { confirm, prompt, showSuccess } = useFeedback();
  const { handleUnauthorized, refreshSkillsFactory } = useOperator();
  const [detail, setDetail] = useState(EMPTY_DETAIL);
  const [detailState, setDetailState] = useState({ loading: true, error: "" });
  const [version, setVersion] = useState(null);
  const [versionState, setVersionState] = useState({ loading: false, error: "" });
  const [packageView, setPackageView] = useState(EMPTY_PACKAGE);
  const [metadataForm, setMetadataForm] = useState(buildFactorySkillMetadataForm(null));
  const [versionForm, setVersionForm] = useState(buildEmptyInstructionsVersionForm());
  const [reviewResult, setReviewResult] = useState(null);
  const [busy, setBusy] = useState(false);
  const [actionError, setActionError] = useState("");

  // The operator functions change on each render; the loaders must not.
  const unauthorizedRef = useRef(handleUnauthorized);
  unauthorizedRef.current = handleUnauthorized;

  function failed(error) {
    if (error?.status === 401) {
      unauthorizedRef.current();
      return "";
    }
    return error?.message || String(error);
  }

  const loadDetail = useCallback(async () => {
    setDetailState((current) => ({ ...current, loading: true }));
    try {
      const next = parseSkillDetail(await fetchJson(skillsFactorySkillPath(skillId)));
      setDetail(next);
      setMetadataForm(buildFactorySkillMetadataForm(next.skill));
      setDetailState({ loading: false, error: "" });
    } catch (error) {
      setDetail(EMPTY_DETAIL);
      setDetailState({ loading: false, error: failed(error) });
    }
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [skillId]);

  const loadVersion = useCallback(async () => {
    if (!(versionNumber > 0)) {
      setVersion(null);
      setVersionState({ loading: false, error: "" });
      return;
    }
    setVersionState({ loading: true, error: "" });
    try {
      setVersion(normalizeSkillVersion(await fetchJson(skillsFactorySkillPath(skillId, versionNumber))));
      setVersionState({ loading: false, error: "" });
    } catch (error) {
      setVersion(null);
      setVersionState({ loading: false, error: failed(error) });
    }
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [skillId, versionNumber]);

  useEffect(() => {
    setVersionForm(buildEmptyInstructionsVersionForm());
    setReviewResult(null);
    setActionError("");
    loadDetail();
  }, [loadDetail]);

  useEffect(() => {
    setPackageView(EMPTY_PACKAGE);
    loadVersion();
  }, [loadVersion]);

  // Runs one change of the skill. A failure shows above the skill detail.
  async function change(action) {
    setBusy(true);
    setActionError("");
    try {
      return await action();
    } catch (error) {
      setActionError(failed(error));
      return undefined;
    } finally {
      setBusy(false);
    }
  }

  async function reloadAll() {
    await Promise.all([loadDetail(), loadVersion(), refreshSkillsFactory()]);
  }

  async function saveMetadata() {
    const { payload, error } = buildFactorySkillMetadataPayload(metadataForm);
    if (error) {
      setActionError(error);
      return;
    }
    const saved = await change(() =>
      fetchJson(skillsFactorySkillPath(skillId), { method: "PATCH", body: JSON.stringify(payload) }),
    );
    if (saved) {
      showSuccess(`Skill ${payload.name} is saved.`);
      await Promise.all([loadDetail(), refreshSkillsFactory()]);
    }
  }

  async function createInstructionsVersion() {
    const { payload, error } = buildInstructionsVersionPayload(versionForm);
    if (error) {
      setActionError(error);
      return;
    }
    const created = await change(() =>
      fetchJson(skillsFactorySkillPath(skillId, 0, "versions"), {
        method: "POST",
        body: JSON.stringify(payload),
      }),
    );
    if (created) {
      const createdVersion = normalizeSkillVersion(created);
      setVersionForm(buildEmptyInstructionsVersionForm());
      showSuccess(`Draft version ${createdVersion.version} is created. Approve it to make it current.`);
      await loadDetail();
      onOpenVersion(createdVersion.version);
    }
  }

  function copySelectedVersion() {
    if (version?.kind !== "instructions") {
      return;
    }
    setVersionForm({ usage: version.usage, matchTermsText: version.matchTerms.join("\n") });
  }

  async function approveVersion(target) {
    const confirmed = await confirm({
      title: `Approve version ${target.version}`,
      message:
        target.kind === "program"
          ? "The controller runs the static checks and the tests of the skill chain. A version that passes becomes the current version, and child skills move to it after their tests pass."
          : "The version becomes the current version of the skill.",
      confirmLabel: "Approve",
    });
    if (!confirmed) {
      return;
    }
    const result = await change(async () => {
      try {
        return reviewedSkillVersion(
          await fetchJson(skillsFactorySkillPath(skillId, target.version, "approve"), { method: "POST" }),
        );
      } catch (error) {
        // A rejected program version can come back as an error with the review in the body.
        const rejected = reviewedSkillVersion(error?.payload);
        if (rejected) {
          return rejected;
        }
        throw error;
      }
    });
    if (result) {
      setReviewResult(result);
      if (result.status === "approved") {
        showSuccess(`Version ${target.version} is approved and is the current version.`);
      }
    }
    await reloadAll();
  }

  async function revokeVersion(target) {
    const reason = await prompt({
      title: `Revoke version ${target.version}`,
      message:
        "The skill goes back to its previous approved version. Without such a version the skill becomes unavailable. Child skills on this version are blocked until their tests pass on the previous version.",
      label: "Reason (required)",
      confirmLabel: "Revoke",
      danger: true,
    });
    if (reason === null || !reason.trim()) {
      return;
    }
    const revoked = await change(() =>
      fetchJson(skillsFactorySkillPath(skillId, target.version, "revoke"), {
        method: "POST",
        body: JSON.stringify({ reason: reason.trim() }),
      }),
    );
    if (revoked) {
      setReviewResult(null);
      showSuccess(`Version ${target.version} is revoked.`);
    }
    await reloadAll();
  }

  async function showPackageFile(path) {
    if (packageView.version === versionNumber && packageView.files.length > 0) {
      setPackageView((current) => ({ ...current, selectedPath: path }));
      return;
    }
    setPackageView({ ...EMPTY_PACKAGE, version: versionNumber, selectedPath: path, loading: true });
    try {
      const payload = await fetchJson(skillsFactorySkillPath(skillId, versionNumber, "package"));
      setPackageView({
        version: versionNumber,
        files: Array.isArray(payload.files) ? payload.files : [],
        selectedPath: path,
        loading: false,
        error: "",
      });
    } catch (error) {
      setPackageView((current) => ({ ...current, loading: false, error: failed(error) }));
    }
  }

  return {
    actionError,
    approveVersion,
    busy,
    copySelectedVersion,
    createInstructionsVersion,
    detail,
    detailState,
    metadataForm,
    packageView,
    reload: reloadAll,
    reviewResult,
    revokeVersion,
    saveMetadata,
    setMetadataForm,
    setVersionForm,
    showPackageFile,
    version,
    versionForm,
    versionState,
  };
}
