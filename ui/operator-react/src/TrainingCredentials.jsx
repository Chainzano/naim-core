import React, { useCallback, useEffect, useId, useState } from "react";

export function TrainingCredentialSelect({ id, value = "", disabled, readonly, onChange, onBlur, onFocus, rawErrors = [], registry }) {
  const { credentialProfiles = [], storageNode, sourceType } = registry.formContext;
  const available = credentialProfiles.filter(profile => profile.node_name === storageNode && profile.kind === sourceType);
  const unavailable = Boolean(value && !available.some(profile => profile.id === value));
  return <><select id={id} className="text-input" value={value} disabled={disabled || readonly} aria-invalid={rawErrors.length > 0 || unavailable}
    onChange={event => onChange(event.target.value)} onBlur={event => onBlur?.(id,event.target.value)} onFocus={event => onFocus?.(id,event.target.value)}>
    <option value="">Public source · no credential</option>{unavailable && <option value={value} disabled>Selected profile is unavailable for this source</option>}{available.map(profile => <option key={profile.id} value={profile.id}>{profile.label} · {profile.source_scope}</option>)}
  </select>{unavailable && <p role="alert">Choose a profile for the selected node and source type, or select a public source.</p>}</>;
}

export default function TrainingCredentials({ fetchJson, path, canRegister, onRegistered, Help }) {
  const [profiles, setProfiles] = useState([]); const [nodes, setNodes] = useState([]);
  const [id, setId] = useState(() => crypto.randomUUID()); const [label, setLabel] = useState(""); const [node, setNode] = useState("");
  const [kind, setKind] = useState("huggingface"); const [scope, setScope] = useState(""); const [endpoint, setEndpoint] = useState("");
  const [savedLogin, setSavedLogin] = useState(true); const [token, setToken] = useState(""); const [access, setAccess] = useState(""); const [secret, setSecret] = useState(""); const [session, setSession] = useState("");
  const [busy, setBusy] = useState(false); const [error, setError] = useState(""); const [message, setMessage] = useState(""); const prefix = useId();
  const reload = useCallback(async () => {
    const [credentials, resources] = await Promise.all([fetchJson(path("credentials")), fetchJson(path("resources"))]);
    setProfiles(credentials.profiles || []); setNodes(resources.storage_nodes || []);
  }, [fetchJson, path]);
  useEffect(() => { reload().catch(error => setError(error.message)); }, [reload]);
  function edit(profile) {
    setId(profile?.id || crypto.randomUUID()); setLabel(profile?.label || ""); setNode(profile?.node_name || "");
    setKind(profile?.kind || "huggingface"); setScope(profile?.source_scope || ""); setEndpoint(profile?.endpoint_url || "");
    setToken(""); setAccess(""); setSecret(""); setSession(""); setError(""); setMessage("");
  }
  async function save(event) {
    event.preventDefault(); setBusy(true); setError(""); setMessage("");
    try {
      await fetchJson(path(`credentials/${id}`), { method:"PUT", headers:{"Content-Type":"application/json"}, body:JSON.stringify({
        id, label:label.trim(), node_name:node, kind, source_scope:scope.trim(), endpoint_url:kind === "s3" ? endpoint.trim() : "",
        use_saved_huggingface_login:kind === "huggingface" && savedLogin,
        credentials:kind === "huggingface" ? (savedLogin ? {} : {token}) : {access_key_id:access, secret_access_key:secret, session_token:session},
      }) });
      setToken(""); setAccess(""); setSecret(""); setSession("");
      await reload(); await onRegistered(); setMessage("Profile saved. The source key is sealed for the selected node.");
    } catch (error) { setError(error.message); } finally { setBusy(false); }
  }
  function field(name, title, help, input) {
    return <div className="wf-field"><div className="wf-field-title"><label htmlFor={`${prefix}-${name}`}>{title}</label>{Help && <Help label={title}>{help}</Help>}</div>{input}</div>;
  }
  return <section aria-label="Training source credentials" className="wf-credential-profiles">
    <details><summary>Source credentials · {profiles.length} configured</summary><p className="list-detail">Use a node-specific profile for private data or models. Public sources do not need one.</p>
    {error && <p role="alert">{error}</p>}{message && <p role="status">{message}</p>}
    <ul className="wf-executor-list">{profiles.map(profile => <li key={profile.id}><strong>{profile.label}</strong><span>{profile.kind === "huggingface" ? "Hugging Face" : "S3"} · {profile.node_name}</span><p className="wf-path">{profile.source_scope}</p>
      {canRegister && <button className="ghost-button" type="button" disabled={busy} onClick={() => edit(profile)} aria-label={`Edit ${profile.label}`}>Edit profile</button>}</li>)}</ul>
    {!profiles.length && <p className="list-detail">No private source profiles are configured.</p>}
    {canRegister ? <><button className="ghost-button" type="button" disabled={busy} onClick={() => edit(null)}>New profile</button>
      <form className="wf-executor-registration" onSubmit={save}>
        {field("name", "Profile name", "A name that helps operators select the correct data or model access.", <input id={`${prefix}-name`} className="text-input" required maxLength={120} disabled={busy} value={label} onChange={event => setLabel(event.target.value)} />)}
        {field("node", "Credential storage node", "Only this registered node can open the sealed source key.", <select id={`${prefix}-node`} className="text-input" required disabled={busy} value={node} onChange={event => setNode(event.target.value)}><option value="">Select storage</option>{nodes.map(node => <option key={node.node_name} value={node.node_name}>{node.node_name}</option>)}</select>)}
        {field("kind", "Credential source type", "Choose the service that will receive the key.", <select id={`${prefix}-kind`} className="text-input" disabled={busy} value={kind} onChange={event => { setKind(event.target.value); setToken(""); setAccess(""); setSecret(""); setSession(""); }}><option value="huggingface">Hugging Face</option><option value="s3">S3 compatible storage</option></select>)}
        {field("scope", "Allowed source", kind === "huggingface" ? "Use owner/repository for one repository, or owner/ for that owner's repositories." : "Use an exact s3://bucket/key or a prefix that ends with a slash. Other sources cannot use this key.", <input id={`${prefix}-scope`} className="text-input" required disabled={busy} value={scope} onChange={event => setScope(event.target.value)} placeholder={kind === "huggingface" ? "organization/repository" : "s3://bucket/data/"} spellCheck={false} />)}
        {kind === "huggingface" ? <><span className="wf-schema-toggle"><label><input type="checkbox" disabled={busy} checked={savedLogin} onChange={event => setSavedLogin(event.target.checked)} />Use saved Hugging Face login</label>{Help && <Help label="Use saved Hugging Face login">Use the login already set in Model Library. The browser does not receive its token. Save this profile again after changing that login.</Help>}</span>
          {!savedLogin && field("token", "Hugging Face profile token", "A token with access to the allowed repository. It is not returned by the profile API.", <input id={`${prefix}-token`} className="text-input" type="password" autoComplete="off" required disabled={busy} value={token} onChange={event => setToken(event.target.value)} />)}</> : <>
          {field("endpoint", "S3 endpoint", "Leave empty for AWS S3. Otherwise use the storage service's HTTP or HTTPS endpoint without a key in the URL.", <input id={`${prefix}-endpoint`} className="text-input" type="url" disabled={busy} value={endpoint} onChange={event => setEndpoint(event.target.value)} spellCheck={false} />)}
          {field("access", "S3 access key ID", "The access identity for the allowed bucket or prefix.", <input id={`${prefix}-access`} className="text-input" required disabled={busy} value={access} onChange={event => setAccess(event.target.value)} autoComplete="off" spellCheck={false} />)}
          {field("secret", "S3 secret key", "The private key for this access identity.", <input id={`${prefix}-secret`} className="text-input" type="password" required disabled={busy} value={secret} onChange={event => setSecret(event.target.value)} autoComplete="off" />)}
          {field("session", "S3 session token", "Only required for temporary S3 credentials.", <input id={`${prefix}-session`} className="text-input" type="password" disabled={busy} value={session} onChange={event => setSession(event.target.value)} autoComplete="off" />)}
        </>}
        <button className="primary-button" type="submit" disabled={busy}>{busy ? "Saving…" : "Save source profile"}</button>
      </form></> : <p className="list-detail">An administrator creates and updates source profiles. Operators select a profile in the graph.</p>}
    </details></section>;
}
