import { KnowledgeBaseSelectorModal } from "../../KnowledgeBaseSelectorModal.jsx";
import { FIELD_INFO } from "../constants.js";
import { FeatureToggle, SectionHeader } from "../controls.jsx";
import { usePlaneForm } from "../PlaneFormContext.jsx";

export function FeatureTogglesSection() {
  const {
    form,
    knowledgeSelectorOpen,
    selectKnowledgeIds,
    setKnowledgeSelectorOpen,
    toggleFeature,
    toggleKnowledgeSelection,
    unselectKnowledgeIds,
  } = usePlaneForm();
  return (
    <>
      <SectionHeader
        title="Features"
        description="Plane-wide capabilities and the knowledge merge setting."
      />
      <div className="plane-features-grid">
        <FeatureToggle
          title="Skills"
          info={FIELD_INFO.skillsEnabled}
          active={form.planeMode === "llm" && form.skillsEnabled}
          disabled={form.planeMode !== "llm"}
          disabledLabel="LLM only"
          onToggle={toggleFeature("skillsEnabled")}
        />
        <FeatureToggle
          title="Isolated Browsing"
          info={FIELD_INFO.browsingEnabled}
          active={form.planeMode === "llm" && form.browsingEnabled}
          disabled={form.planeMode !== "llm"}
          disabledLabel="LLM only"
          onToggle={toggleFeature("browsingEnabled")}
        />
        <FeatureToggle
          title="Knowledge Base"
          info={FIELD_INFO.knowledgeEnabled}
          active={form.planeMode === "llm" && form.knowledgeEnabled}
          disabled={form.planeMode !== "llm"}
          disabledLabel="LLM only"
          onToggle={toggleFeature("knowledgeEnabled")}
        />
        <FeatureToggle
          title="Context Compression"
          info={FIELD_INFO.contextCompressionEnabled}
          active={form.planeMode === "llm" && form.contextCompressionEnabled}
          disabled={form.planeMode !== "llm"}
          disabledLabel="LLM only"
          onToggle={toggleFeature("contextCompressionEnabled")}
        />
        <FeatureToggle
          title="Tool Disclosure"
          info={FIELD_INFO.toolDisclosureEnabled}
          active={form.planeMode === "llm" && form.toolDisclosureEnabled}
          disabled={form.planeMode !== "llm"}
          disabledLabel="LLM only"
          onToggle={toggleFeature("toolDisclosureEnabled")}
        />
        <FeatureToggle
          title="TurboQuant"
          info={FIELD_INFO.turboquantEnabled}
          active={form.planeMode === "llm" && form.turboquantEnabled}
          disabled={form.planeMode !== "llm"}
          disabledLabel="LLM only"
          onToggle={toggleFeature("turboquantEnabled")}
        />
        <FeatureToggle
          title="Voice Listener"
          info={FIELD_INFO.voiceListenerEnabled}
          active={form.planeMode === "llm" && form.voiceListenerEnabled}
          disabled={form.planeMode !== "llm"}
          disabledLabel="LLM only"
          onToggle={toggleFeature("voiceListenerEnabled")}
        />
        <FeatureToggle
          title="Voice Maker"
          info={FIELD_INFO.voiceMakerEnabled}
          active={form.planeMode === "llm" && form.voiceMakerEnabled}
          disabled={form.planeMode !== "llm"}
          disabledLabel="LLM only"
          onToggle={toggleFeature("voiceMakerEnabled")}
        />
        <FeatureToggle
          title="Maglev Service"
          info={FIELD_INFO.maglevServiceEnabled}
          active={form.planeMode === "llm" && form.maglevServiceEnabled}
          disabled={form.planeMode !== "llm"}
          disabledLabel="LLM only"
          onToggle={toggleFeature("maglevServiceEnabled")}
        />
        <FeatureToggle
          title="App"
          info={FIELD_INFO.appEnabled}
          active={form.appEnabled}
          onToggle={toggleFeature("appEnabled")}
        />
        <FeatureToggle
          title="Secured Connection"
          info={FIELD_INFO.securedConnectionEnabled}
          active={form.securedConnectionEnabled}
          onToggle={toggleFeature("securedConnectionEnabled")}
        />
        <FeatureToggle
          title="Skip knowledge merge"
          info={FIELD_INFO.skipKnowledgeMerge}
          active={form.skipKnowledgeMerge || form.securedConnectionEnabled}
          disabled={form.securedConnectionEnabled}
          disabledLabel="Secured"
          onToggle={toggleFeature("skipKnowledgeMerge")}
        />
      </div>
      <KnowledgeBaseSelectorModal
        open={knowledgeSelectorOpen}
        selectedKnowledgeIds={form.selectedKnowledgeIds}
        onClose={() => setKnowledgeSelectorOpen(false)}
        onToggleKnowledge={toggleKnowledgeSelection}
        onSelectAll={selectKnowledgeIds}
        onUnselectAll={unselectKnowledgeIds}
      />
    </>
  );
}
