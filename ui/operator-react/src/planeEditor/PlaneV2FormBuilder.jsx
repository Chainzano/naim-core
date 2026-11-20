import { useState } from "react";
import { buildSkillsFactoryGroupTree, collectGroupSkillIds, collectSkillsFactoryTreePaths, filterPlaneSelectableSkills } from "../skillsFactory.js";
import { VOICE_MAKER_DEFAULT_ENGINE, VOICE_MAKER_DEFAULT_MOUNT_PATH } from "./constants.js";
import { NodeNameDatalist, buildNodeInputListId, updatePlaneDialogForm } from "./controls.jsx";
import { buildExtraAppState, chooseDefaultPlaneNode, deriveVllmTunedConfigFolder, filterUserStorageItems, inferModelFormat, inferModelQuantization, isOmniVoiceModelLibraryItem, isWhisperModelLibraryItem, normalizeSearchText, normalizeShareModeGpuFraction, syncDerivedPlaneFields, whisperModelMountPath } from "./formHelpers.js";
import { buildNewPlaneFormState } from "./formState.js";
import { PlaneFormContext } from "./PlaneFormContext.jsx";
import { AppAdvancedSection } from "./sections/AppAdvancedSection.jsx";
import { BasicsSection } from "./sections/BasicsSection.jsx";
import { FeatureDetailsSection } from "./sections/FeatureDetailsSection.jsx";
import { FeatureTogglesSection } from "./sections/FeatureTogglesSection.jsx";
import { HooksSection } from "./sections/HooksSection.jsx";
import { InteractionDefaultsSection } from "./sections/InteractionDefaultsSection.jsx";
import { ModelEngineSection } from "./sections/ModelEngineSection.jsx";
import { NetworkingSection } from "./sections/NetworkingSection.jsx";
import { OverridesSection } from "./sections/OverridesSection.jsx";
import { PlacementSection } from "./sections/PlacementSection.jsx";
import { RuntimeTuningSection } from "./sections/RuntimeTuningSection.jsx";
import { SkillsSourcesSection } from "./sections/SkillsSourcesSection.jsx";
import { StorageSection } from "./sections/StorageSection.jsx";
import { VoiceFeaturesSection } from "./sections/VoiceFeaturesSection.jsx";
import { responseFeatureRequirements, validatePlaneV2Form } from "./validation.js";

// Renders the plane form. Without `step` it renders every section.
export function PlaneV2FormBuilder({
  dialog,
  setDialog,
  languageOptions,
  modelLibraryItems = [],
  skillsFactoryItems = [],
  skillsFactoryGroups = [],
  userStorageItems = [],
  hostdHosts = [],
  peerLinks = null,
  showValidation = false,
  step = "",
}) {
  const form = dialog.form || buildNewPlaneFormState();
  const responseRequirements = responseFeatureRequirements(form);
  const rawValidation = validatePlaneV2Form(form);
  const validation = showValidation ? rawValidation : { errors: [], warnings: [] };
  const [factorySkillFilter, setFactorySkillFilter] = useState("");
  const [securedUserFilter, setSecuredUserFilter] = useState("");
  const [knowledgeSelectorOpen, setKnowledgeSelectorOpen] = useState(false);
  const [selectedFactoryGroupPath, setSelectedFactoryGroupPath] = useState("");
  const [expandedFactoryGroupPaths, setExpandedFactoryGroupPaths] = useState([""]);
  const topologyNodes = Array.isArray(form.topologyNodes) ? form.topologyNodes : [];
  const activeTopologyNodes = topologyNodes.filter((node) => String(node?.name || "").trim());
  const workerAssignments = Array.isArray(form.workerAssignments) ? form.workerAssignments : [];
  const activeAssignments = workerAssignments.filter(
    (assignment) => String(assignment?.node || "").trim() || String(assignment?.gpuDevice || "").trim(),
  );
  const nodeOptionsListId = buildNodeInputListId("hostd");
  const topologySummary =
    activeTopologyNodes.length > 0
      ? `${activeTopologyNodes.length} node(s), ${activeTopologyNodes.filter((node) => node.executionMode === "worker-only").length} worker-only, ${activeTopologyNodes.filter((node) => node.executionMode === "infer-only").length} infer-only`
      : "No topology nodes configured.";
  const assignmentSummary = `${activeAssignments.length} assignment row(s) for ${Number(form.workers || 0)} worker(s).`;
  function firstMatching(items, fragments) {
    return items.find((item) => fragments.some((fragment) => item.includes(fragment))) || "";
  }
  function fieldError(...fragments) {
    return firstMatching(validation.errors, fragments);
  }
  function fieldWarning(...fragments) {
    return firstMatching(validation.warnings, fragments);
  }
  function inputClassName(invalid) {
    return invalid ? "text-input is-invalid" : "text-input";
  }
  const prefixMatchUnitError = fieldError(
    "vLLM prefix match unit must be a whole number",
  );
  function bindText(key) {
    return (event) =>
      updatePlaneDialogForm(setDialog, (current) => {
        const next = {
          ...current,
          [key]: event.target.value,
        };
        if (key === "planeName") {
          return syncDerivedPlaneFields(next);
        }
        if (key === "servedModelName") {
          next.servedModelNameManual = true;
        }
        if (key === "serverName") {
          next.serverNameManual = true;
        }
        return next;
      });
  }
  function bindNumber(key) {
    return (event) =>
      updatePlaneDialogForm(setDialog, (current) => ({
        ...current,
        [key]: event.target.value,
      }));
  }
  function bindShareMode() {
    return (event) =>
      updatePlaneDialogForm(setDialog, (current) => {
        const nextShareMode = event.target.value;
        return {
          ...current,
          shareMode: nextShareMode,
          gpuFraction: normalizeShareModeGpuFraction(nextShareMode, current.gpuFraction),
        };
      });
  }
  function bindCheck(key) {
    return (event) =>
      updatePlaneDialogForm(setDialog, (current) => {
        const next = {
          ...current,
          [key]: event.target.checked,
        };
        if (key === "appEnabled" && event.target.checked && !next.appNode && next.topologyEnabled) {
          next.appNode = next.inferNode || next.workerNode || "";
        }
        if (key === "appHostEnabled" && !event.target.checked) {
          next.appHostAddress = "";
          next.appHostSshKeyPath = "";
          next.appHostUsername = "";
          next.appHostPassword = "";
        }
        if (key === "vllmTunedConfigEnabled" && event.target.checked && !next.vllmTunedConfigFolder) {
          next.vllmTunedConfigFolder = deriveVllmTunedConfigFolder(next.planeName);
        }
        return next;
      });
  }
  function updateExtraApp(index, updater) {
    updatePlaneDialogForm(setDialog, (current) => {
      const extraApps = Array.isArray(current.extraApps) ? [...current.extraApps] : [];
      if (index < 0 || index >= extraApps.length) {
        return current;
      }
      extraApps[index] =
        typeof updater === "function" ? updater(extraApps[index]) : { ...extraApps[index], ...updater };
      return {
        ...current,
        extraApps,
      };
    });
  }
  function addExtraApp() {
    updatePlaneDialogForm(setDialog, (current) => ({
      ...current,
      extraApps: [
        ...(Array.isArray(current.extraApps) ? current.extraApps : []),
        buildExtraAppState({
          name: `app-${(Array.isArray(current.extraApps) ? current.extraApps.length : 0) + 1}`,
          node:
            current.topologyEnabled ? current.appNode || current.inferNode || current.workerNode || "" : "",
        }),
      ],
    }));
  }
  function removeExtraApp(index) {
    updatePlaneDialogForm(setDialog, (current) => ({
      ...current,
      extraApps: (Array.isArray(current.extraApps) ? current.extraApps : []).filter(
        (_, itemIndex) => itemIndex !== index,
      ),
    }));
  }
  function bindPlaneMode() {
    return (event) =>
      updatePlaneDialogForm(setDialog, (current) => {
        const nextPlaneMode = event.target.value;
        return syncDerivedPlaneFields({
          ...current,
          planeMode: nextPlaneMode,
          skillsEnabled: nextPlaneMode === "llm" ? current.skillsEnabled : false,
          browsingEnabled: nextPlaneMode === "llm" ? current.browsingEnabled : false,
          knowledgeEnabled: nextPlaneMode === "llm" ? current.knowledgeEnabled : false,
          voiceListenerEnabled: nextPlaneMode === "llm" ? current.voiceListenerEnabled : false,
          voiceMakerEnabled: nextPlaneMode === "llm" ? current.voiceMakerEnabled : false,
          browserSessionEnabled:
            nextPlaneMode === "llm" ? current.browserSessionEnabled : false,
        });
      });
  }
  function toggleFeature(key) {
    return () =>
      updatePlaneDialogForm(setDialog, (current) => {
        const nextValue = !current[key];
        const next = {
          ...current,
          [key]: nextValue,
        };
        if (key === "browsingEnabled" && !nextValue) {
          next.browserSessionEnabled = false;
        }
        if (key === "knowledgeEnabled" && nextValue) {
          window.setTimeout(() => setKnowledgeSelectorOpen(true), 0);
        }
        return next;
      });
  }
  function toggleKnowledgeSelection(knowledgeId) {
    if (!knowledgeId) {
      return;
    }
    updatePlaneDialogForm(setDialog, (current) => {
      const currentIds = new Set(
        Array.isArray(current.selectedKnowledgeIds) ? current.selectedKnowledgeIds : [],
      );
      if (currentIds.has(knowledgeId)) {
        currentIds.delete(knowledgeId);
      } else {
        currentIds.add(knowledgeId);
      }
      return {
        ...current,
        selectedKnowledgeIds: [...currentIds],
      };
    });
  }
  function selectKnowledgeIds(knowledgeIds) {
    updatePlaneDialogForm(setDialog, (current) => {
      const currentIds = new Set(
        Array.isArray(current.selectedKnowledgeIds) ? current.selectedKnowledgeIds : [],
      );
      for (const knowledgeId of knowledgeIds) {
        if (knowledgeId) {
          currentIds.add(knowledgeId);
        }
      }
      return {
        ...current,
        selectedKnowledgeIds: [...currentIds],
      };
    });
  }
  function unselectKnowledgeIds(knowledgeIds) {
    updatePlaneDialogForm(setDialog, (current) => {
      const currentIds = new Set(
        Array.isArray(current.selectedKnowledgeIds) ? current.selectedKnowledgeIds : [],
      );
      for (const knowledgeId of knowledgeIds) {
        currentIds.delete(knowledgeId);
      }
      return {
        ...current,
        selectedKnowledgeIds: [...currentIds],
      };
    });
  }
  function resetDerivedField(key) {
    updatePlaneDialogForm(setDialog, (current) => {
      if (key === "servedModelName") {
        return syncDerivedPlaneFields({
          ...current,
          servedModelNameManual: false,
        });
      }
      if (key === "serverName") {
        return syncDerivedPlaneFields({
          ...current,
          serverNameManual: false,
        });
      }
      return current;
    });
  }
  function selectLocalModel(item) {
    updatePlaneDialogForm(setDialog, (current) => {
      const planeName = String(current.planeName || "").trim();
      const fallbackName = item?.name || item?.path?.split("/").pop() || planeName || "model";
      const sourceFormat = inferModelFormat(item);
      const sourceQuantization = inferModelQuantization(item);
      // A model directory (safetensors, FP8) is served by vLLM as it is;
      // only GGUF and other files go through llama.cpp.
      const modelDirectory = sourceFormat === "model-directory";
      return {
        ...current,
        ...(modelDirectory
          ? { runtimeEngine: "vllm", distributedBackend: "mp", inferReplicas: 1 }
          : {}),
        modelSourceType: "library",
        modelPath: item?.path || "",
        modelRef: item?.model_id || item?.name || item?.path || "",
        materializationMode: "prepare_on_worker",
        materializationLocalPath: item?.path || "",
        materializationSourceNodeName: item?.node_name || "",
        materializationSourcePaths: Array.isArray(item?.paths) ? item.paths : [],
        materializationSourceFormat: sourceFormat || "",
        materializationSourceQuantization: sourceQuantization,
        materializationDesiredOutputFormat: modelDirectory ? "model-directory" : "gguf",
        modelQuantization: sourceQuantization,
        modelKeepSource: false,
        modelWritebackEnabled: true,
        modelWritebackIfMissing: true,
        modelWritebackTargetNodeName: item?.node_name || "",
        servedModelName: current.servedModelNameManual
          ? current.servedModelName
          : fallbackName.replace(/\s+/g, "-").toLowerCase(),
      };
    });
  }
  function selectVoiceListenerModel(item) {
    updatePlaneDialogForm(setDialog, (current) => ({
      ...current,
      voiceListenerModelPath: item?.path || "",
      voiceListenerModelRef: item?.model_id || item?.name || item?.path || "whisper",
      voiceListenerModelNodeName: item?.node_name || "",
      voiceListenerModelPaths: Array.isArray(item?.paths) ? item.paths : [],
      voiceListenerModelMountPath: whisperModelMountPath(item),
    }));
  }
  function selectVoiceMakerModel(item) {
    const itemText = normalizeSearchText(
      [item?.name, item?.model_id, item?.path, item?.format].join(" "),
    );
    const legacyOmniVoice = itemText.includes("omnivoice");
    updateForm({
      voiceMakerModelPath: item?.path || "",
      voiceMakerModelRef: item?.model_id || item?.name || item?.path || (legacyOmniVoice ? "omnivoice" : "qwen3-tts"),
      voiceMakerModelNodeName: item?.node_name || "",
      voiceMakerModelPaths: Array.isArray(item?.paths) ? item.paths : [],
      voiceMakerEngine: legacyOmniVoice ? "omnivoice" : VOICE_MAKER_DEFAULT_ENGINE,
      voiceMakerModelMountPath: legacyOmniVoice ? "/models/omnivoice" : VOICE_MAKER_DEFAULT_MOUNT_PATH,
    });
  }
  function updateTopologyNodes(update) {
    updatePlaneDialogForm(setDialog, (current) => ({
      ...current,
      topologyNodes:
        typeof update === "function" ? update(current.topologyNodes || []) : update,
    }));
  }
  function updateWorkerAssignments(update) {
    updatePlaneDialogForm(setDialog, (current) => ({
      ...current,
      workerAssignments:
        typeof update === "function" ? update(current.workerAssignments || []) : update,
    }));
  }
  function enableSingleHostLayout() {
    updatePlaneDialogForm(setDialog, (current) => ({
      ...current,
      executionNode: chooseDefaultPlaneNode(hostdHosts, "execution"),
      topologyEnabled: false,
      topologyNodes: [],
      inferNode: "",
      workerNode: "",
      appNode: "",
      workerAssignmentsEnabled: false,
      workerAssignments: [],
    }));
  }
  function generateSplitHostLayout() {
    updatePlaneDialogForm(setDialog, (current) => {
      const workerCount = Math.max(1, Number(current.workers || 1));
      const topologyNodesValue = [
        { name: "infer-hostd", executionMode: "infer-only", gpuMemoryText: "" },
        ...Array.from({ length: workerCount }, (_, index) => ({
          name: `worker-hostd-${String.fromCharCode(97 + index)}`,
          executionMode: "worker-only",
          gpuMemoryText: "0=24576",
        })),
      ];
      const assignmentsValue = Array.from({ length: workerCount }, (_, index) => ({
        node: `worker-hostd-${String.fromCharCode(97 + index)}`,
        gpuDevice: "0",
      }));
      return {
        ...current,
        runtimeEngine: "llama.cpp",
        inferReplicas: workerCount,
        executionNode: "infer-hostd",
        topologyEnabled: true,
        topologyNodes: topologyNodesValue,
        inferNode: "infer-hostd",
        workerNode: "",
        appNode: current.appEnabled ? "infer-hostd" : current.appNode,
        workerAssignmentsEnabled: true,
        workerAssignments: assignmentsValue,
      };
    });
  }
  function matchAssignmentsToWorkers() {
    updateWorkerAssignments((currentAssignments) => {
      const workerCount = Math.max(1, Number(form.workers || 1));
      const items = Array.isArray(currentAssignments) ? currentAssignments : [];
      if (items.length === workerCount) {
        return items;
      }
      if (items.length > workerCount) {
        return items.slice(0, workerCount);
      }
      return [
        ...items,
        ...Array.from({ length: workerCount - items.length }, () => ({
          node: form.workerNode || "",
          gpuDevice: form.workerGpuDevice || "",
        })),
      ];
    });
  }
  function toggleFactorySkill(skillId) {
    updatePlaneDialogForm(setDialog, (current) => {
      const currentIds = Array.isArray(current.factorySkillIds) ? current.factorySkillIds : [];
      return {
        ...current,
        factorySkillIds: currentIds.includes(skillId)
          ? currentIds.filter((item) => item !== skillId)
          : [...currentIds, skillId],
      };
    });
  }
  function toggleSecuredConnectionUser(userId) {
    updatePlaneDialogForm(setDialog, (current) => {
      const currentIds = Array.isArray(current.securedConnectionUserIds)
        ? current.securedConnectionUserIds
        : [];
      return {
        ...current,
        securedConnectionUserIds: currentIds.includes(userId)
          ? currentIds.filter((item) => item !== userId)
          : [...currentIds, userId],
      };
    });
  }
  function applyFactoryGroupSelection(groupPath, nextSelected) {
    updatePlaneDialogForm(setDialog, (current) => {
      const currentIds = new Set(Array.isArray(current.factorySkillIds) ? current.factorySkillIds : []);
      for (const skillId of collectGroupSkillIds(skillsFactoryItems, groupPath)) {
        if (nextSelected) {
          currentIds.add(skillId);
        } else {
          currentIds.delete(skillId);
        }
      }
      return {
        ...current,
        factorySkillIds: [...currentIds],
      };
    });
  }
  const filteredFactorySkills = filterPlaneSelectableSkills(
    skillsFactoryItems,
    factorySkillFilter,
    selectedFactoryGroupPath,
  );
  const filteredSecuredUsers = filterUserStorageItems(userStorageItems, securedUserFilter);
  const factoryGroupTree = buildSkillsFactoryGroupTree(skillsFactoryItems, skillsFactoryGroups);
  const factoryTreePaths = collectSkillsFactoryTreePaths(factoryGroupTree);
  const whisperModelLibraryItems = (Array.isArray(modelLibraryItems) ? modelLibraryItems : [])
    .filter(isWhisperModelLibraryItem);
  const omniVoiceModelLibraryItems = (Array.isArray(modelLibraryItems) ? modelLibraryItems : [])
    .filter(isOmniVoiceModelLibraryItem);
  const expandedFactoryGroupPathSet = new Set(expandedFactoryGroupPaths);
  function renderFactoryGroupNode(node) {
    const isExpanded = expandedFactoryGroupPathSet.has(node.path || "");
    const hasChildren = node.children.length > 0;
    return (
      <div className="skills-factory-group-node" key={node.path || "__root__"}>
        <div className="skills-factory-group-row">
          <button
            className={`ghost-button compact-button skills-factory-group-toggle ${isExpanded ? "is-expanded" : ""}`}
            type="button"
            disabled={!hasChildren}
            onClick={() =>
              setExpandedFactoryGroupPaths((current) => {
                const next = new Set(Array.isArray(current) ? current : [""]);
                if (next.has(node.path || "")) {
                  next.delete(node.path || "");
                } else {
                  next.add(node.path || "");
                }
                return [...next];
              })
            }
            aria-label={isExpanded ? `Collapse ${node.label}` : `Expand ${node.label}`}
          >
            <span className="skills-factory-group-toggle-glyph">{hasChildren ? "▾" : "•"}</span>
          </button>
          <button
            className={`ghost-button skills-factory-group-button ${selectedFactoryGroupPath === node.path ? "is-active" : ""}`}
            type="button"
            onClick={() => setSelectedFactoryGroupPath(node.path)}
          >
            <span className="skills-factory-group-copy">
              <span>{node.label}</span>
              {node.direct_skill_count > 0 ? (
                <span className="skills-factory-group-meta">{node.direct_skill_count} direct</span>
              ) : null}
            </span>
            <span className="tag">{node.total_skill_count}</span>
          </button>
          {node.path ? (
            <div className="plane-form-section-actions">
              <button
                className="ghost-button compact-button"
                type="button"
                onClick={() => applyFactoryGroupSelection(node.path, true)}
              >
                Select group
              </button>
              <button
                className="ghost-button compact-button"
                type="button"
                onClick={() => applyFactoryGroupSelection(node.path, false)}
              >
                Clear group
              </button>
            </div>
          ) : null}
        </div>
        {hasChildren && isExpanded ? (
          <div className="skills-factory-group-children">
            {node.children.map((child) => renderFactoryGroupNode(child))}
          </div>
        ) : null}
      </div>
    );
  }

  const showStep = (key) => !step || step === key;
  const context = {
    addExtraApp,
    assignmentSummary,
    bindCheck,
    bindNumber,
    bindPlaneMode,
    bindShareMode,
    bindText,
    enableSingleHostLayout,
    factoryGroupTree,
    factorySkillFilter,
    factoryTreePaths,
    fieldError,
    fieldWarning,
    filteredFactorySkills,
    filteredSecuredUsers,
    firstMatching,
    form,
    generateSplitHostLayout,
    inputClassName,
    knowledgeSelectorOpen,
    languageOptions,
    matchAssignmentsToWorkers,
    modelLibraryItems,
    nodeOptionsListId,
    omniVoiceModelLibraryItems,
    prefixMatchUnitError,
    removeExtraApp,
    renderFactoryGroupNode,
    resetDerivedField,
    responseRequirements,
    securedUserFilter,
    selectKnowledgeIds,
    selectLocalModel,
    selectVoiceListenerModel,
    selectVoiceMakerModel,
    selectedFactoryGroupPath,
    setDialog,
    setExpandedFactoryGroupPaths,
    setFactorySkillFilter,
    setKnowledgeSelectorOpen,
    setSecuredUserFilter,
    setSelectedFactoryGroupPath,
    skillsFactoryItems,
    toggleFactorySkill,
    toggleFeature,
    toggleKnowledgeSelection,
    toggleSecuredConnectionUser,
    topologySummary,
    unselectKnowledgeIds,
    updateExtraApp,
    updateTopologyNodes,
    updateWorkerAssignments,
    validation,
    whisperModelLibraryItems,
  };

  return (
    <PlaneFormContext.Provider value={context}>
      <div className="plane-form-builder">
        <NodeNameDatalist id={nodeOptionsListId} hostdHosts={hostdHosts} />
        {showStep("basics") ? (
          <>
            <BasicsSection />
          </>
        ) : null}
        {showStep("model") ? (
          <>
            <ModelEngineSection />
          </>
        ) : null}
        {showStep("features") ? (
          <>
            <FeatureTogglesSection />
            <FeatureDetailsSection />
            <VoiceFeaturesSection />
            <SkillsSourcesSection />
            <InteractionDefaultsSection />
          </>
        ) : null}
        {showStep("advanced") ? (
          <>
            <RuntimeTuningSection />
            <NetworkingSection />
            <PlacementSection />
            <OverridesSection />
            <StorageSection />
            <AppAdvancedSection />
            <HooksSection />
          </>
        ) : null}
      </div>
    </PlaneFormContext.Provider>
  );
}
