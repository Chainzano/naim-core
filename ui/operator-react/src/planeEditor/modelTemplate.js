import { fetchJson } from "../app/api.js";

// The desired state of a new plane with one model of the Model Library.
// `parameter` is the place of the model: model, additional_model,
// voice_listener_model or voice_maker_model.
export async function modelTemplate(parameter, model) {
  const query = new URLSearchParams({ [parameter]: model });
  const answer = await fetchJson(`/api/v1/plane-editor/templates/llm?${query}`);
  return answer.desired_state_v2;
}
