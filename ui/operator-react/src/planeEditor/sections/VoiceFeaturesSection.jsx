import { FIELD_INFO, VOICE_MAKER_DEFAULT_PROFILE } from "../constants.js";
import { FieldHint, InfoLabel, ModelLibraryPicker } from "../controls.jsx";
import { usePlaneForm } from "../PlaneFormContext.jsx";

export function VoiceFeaturesSection() {
  const {
    bindCheck,
    bindNumber,
    bindText,
    fieldError,
    form,
    inputClassName,
    omniVoiceModelLibraryItems,
    selectVoiceListenerModel,
    selectVoiceMakerModel,
    whisperModelLibraryItems,
  } = usePlaneForm();
  return (
    <>
      {form.planeMode === "llm" && form.voiceListenerEnabled ? (
        <div className="plane-form-toggle">
          <div className="plane-form-section-header">
            <InfoLabel info={FIELD_INFO.voiceListenerEnabled}>Voice Listener</InfoLabel>
            <p className="plane-form-section-copy">
              Plane-owned whisper.cpp ASR listener and wake phrase configuration.
            </p>
          </div>
          <div className="plane-form-grid">
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceListenerWakePhrase}>Wake phrase</InfoLabel>
              <input
                className={inputClassName(Boolean(fieldError("Voice Listener Wake Phrase is required.")))}
                value={form.voiceListenerWakePhrase}
                onChange={bindText("voiceListenerWakePhrase")}
              />
              <FieldHint message={fieldError("Voice Listener Wake Phrase is required.")} />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceListenerLanguage}>Language</InfoLabel>
              <input
                className="text-input"
                value={form.voiceListenerLanguage}
                onChange={bindText("voiceListenerLanguage")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceListenerModel}>Whisper model path</InfoLabel>
              <input
                className={inputClassName(Boolean(fieldError("Voice Listener requires a Whisper model.")))}
                value={form.voiceListenerModelPath}
                onChange={bindText("voiceListenerModelPath")}
              />
              <FieldHint message={fieldError("Voice Listener requires a Whisper model.")} />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.sourceStorageNode}>Whisper model node</InfoLabel>
              <input
                className="text-input"
                value={form.voiceListenerModelNodeName}
                onChange={bindText("voiceListenerModelNodeName")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceListenerModel}>Container mount path</InfoLabel>
              <input
                className="text-input"
                value={form.voiceListenerModelMountPath}
                onChange={bindText("voiceListenerModelMountPath")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceListenerModel}>Voice image</InfoLabel>
              <input
                className="text-input"
                value={form.voiceListenerImage}
                onChange={bindText("voiceListenerImage")}
              />
            </label>
          </div>
          <div className="field-label">
            <InfoLabel
              info="Choose one whisper.cpp artifact from Model Library. The selected row becomes the Voice Listener model source."
              className="field-label-title"
            >
              Whisper Model Library
            </InfoLabel>
            <ModelLibraryPicker
              items={whisperModelLibraryItems}
              selectedPath={form.voiceListenerModelPath}
              onSelect={selectVoiceListenerModel}
            />
          </div>
        </div>
      ) : null}
      {form.planeMode === "llm" && form.voiceMakerEnabled ? (
        <div className="plane-form-toggle">
          <div className="plane-form-section-header">
            <InfoLabel info={FIELD_INFO.voiceMakerEnabled}>Voice Maker</InfoLabel>
            <p className="plane-form-section-copy">
              Plane-owned streaming text-to-speech service with a stable named voice profile.
            </p>
          </div>
          <div className="plane-form-grid">
            <label className="field-label plane-checkbox">
              <input
                type="checkbox"
                checked={form.voiceMakerPrewarm !== false}
                onChange={bindCheck("voiceMakerPrewarm")}
              />
              <InfoLabel info={FIELD_INFO.voiceMakerPrewarm} className="field-label-inline">
                Prewarm at plane start
              </InfoLabel>
            </label>
            <label className="field-label">
              <InfoLabel info="Short runs one startup probe. Representative also warms medium, long, and concurrent PCM paths before readiness.">
                Prewarm profile
              </InfoLabel>
              <select
                className="text-input"
                value={form.voiceMakerPrewarmProfile}
                onChange={bindText("voiceMakerPrewarmProfile")}
              >
                <option value="representative">Representative</option>
                <option value="short">Short</option>
              </select>
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceMakerEnabled}>Engine</InfoLabel>
              <select
                className="text-input"
                value={form.voiceMakerEngine}
                onChange={bindText("voiceMakerEngine")}
              >
                <option value="qwen3-tts-vllm-omni">Qwen3-TTS with vLLM-Omni</option>
                <option value="omnivoice">OmniVoice (legacy)</option>
              </select>
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceListenerLanguage}>Default language</InfoLabel>
              <select
                className="text-input"
                value={form.voiceMakerLanguage}
                onChange={bindText("voiceMakerLanguage")}
              >
                <option value="ru">Russian</option>
                <option value="en">English</option>
                <option value="de">German</option>
              </select>
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceMakerEnabled}>Voice profile</InfoLabel>
              <input
                className="text-input"
                value={form.voiceMakerProfile}
                onChange={bindText("voiceMakerProfile")}
                placeholder={VOICE_MAKER_DEFAULT_PROFILE}
              />
            </label>
            {form.voiceMakerEngine !== "omnivoice" ? <>
              <label className="field-label">
                <InfoLabel info="Number of codec frames in each steady PCM block. Smaller values reduce delivery gaps but add decoder work.">
                  Codec chunk frames
                </InfoLabel>
                <input className="text-input" type="number" min="1" max="100"
                  value={form.voiceMakerCodecChunkFrames}
                  onChange={bindNumber("voiceMakerCodecChunkFrames")} />
              </label>
              <label className="field-label">
                <InfoLabel info="Number of frames in the first PCM block. Keep this small for low first-audio latency.">
                  Initial codec frames
                </InfoLabel>
                <input className="text-input" type="number" min="1" max="100"
                  value={form.voiceMakerInitialCodecChunkFrames}
                  onChange={bindNumber("voiceMakerInitialCodecChunkFrames")} />
              </label>
              <label className="field-label">
                <InfoLabel info="Comma-separated sizes for the first PCM blocks. Each value must not exceed the steady block size.">
                  Codec chunk ramp
                </InfoLabel>
                <input className="text-input"
                  value={form.voiceMakerCodecChunkRamp}
                  onChange={bindText("voiceMakerCodecChunkRamp")}
                  placeholder="1, 2, 4, 8" />
              </label>
              <label className="field-label">
                <InfoLabel info="Decoder context retained between PCM blocks. This must match the model decoder window.">
                  Codec context frames
                </InfoLabel>
                <input className="text-input" type="number" min="1" max="4096"
                  value={form.voiceMakerCodecLeftContextFrames}
                  onChange={bindNumber("voiceMakerCodecLeftContextFrames")} />
              </label>
              <label className="field-label">
                <InfoLabel info="Maximum number of active output streams kept in the low-latency window.">
                  Active stream window
                </InfoLabel>
                <input className="text-input" type="number" min="1" max="16"
                  value={form.voiceMakerActiveStreamWindow}
                  onChange={bindNumber("voiceMakerActiveStreamWindow")} />
              </label>
              <label className="field-label">
                <InfoLabel info="Maximum concurrent sequences allocated in each Qwen3-TTS stage.">
                  Voice sequences
                </InfoLabel>
                <input className="text-input" type="number" min="1" max="128"
                  value={form.voiceMakerMaxNumSeqs}
                  onChange={bindNumber("voiceMakerMaxNumSeqs")} />
              </label>
              <label className="field-label">
                <InfoLabel info="Exact Stage 0 KV-cache limit in MiB. Use zero to let vLLM calculate the value.">
                  Talker KV cache, MiB
                </InfoLabel>
                <input className="text-input" type="number" min="0" max="65536"
                  value={form.voiceMakerStage0KvCacheMemoryMb}
                  onChange={bindNumber("voiceMakerStage0KvCacheMemoryMb")} />
              </label>
            </> : null}
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceMakerModel}>TTS model path</InfoLabel>
              <input
                className={inputClassName(Boolean(fieldError("Voice Maker requires a TTS model.")))}
                value={form.voiceMakerModelPath}
                onChange={bindText("voiceMakerModelPath")}
              />
              <FieldHint message={fieldError("Voice Maker requires a TTS model.")} />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.sourceStorageNode}>TTS model node</InfoLabel>
              <input
                className="text-input"
                value={form.voiceMakerModelNodeName}
                onChange={bindText("voiceMakerModelNodeName")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceMakerModel}>Container mount path</InfoLabel>
              <input
                className="text-input"
                value={form.voiceMakerModelMountPath}
                onChange={bindText("voiceMakerModelMountPath")}
              />
            </label>
            <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceMakerModel}>Voice image</InfoLabel>
              <input
                className="text-input"
                value={form.voiceMakerImage}
                onChange={bindText("voiceMakerImage")}
              />
            </label>
            {form.voiceMakerEngine === "omnivoice" ? <label className="field-label">
              <InfoLabel info={FIELD_INFO.voiceMakerEnabled}>Legacy voice instruction</InfoLabel>
              <textarea
                className="editor-textarea plane-form-textarea"
                value={form.voiceMakerInstruct}
                onChange={bindText("voiceMakerInstruct")}
                rows={3}
              />
            </label> : null}
          </div>
          <div className="field-label">
            <InfoLabel
              info="Choose a Qwen3-TTS Base or legacy OmniVoice source bundle from Model Library."
              className="field-label-title"
            >
              TTS Model Library
            </InfoLabel>
            <ModelLibraryPicker
              items={omniVoiceModelLibraryItems}
              selectedPath={form.voiceMakerModelPath}
              onSelect={selectVoiceMakerModel}
            />
          </div>
        </div>
      ) : null}
    </>
  );
}
