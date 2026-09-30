# Public response protocol

This Skill defines the public-v1 interaction contract. It applies to any application that supplies tools and an application result schema.

Read the structured `response_preferences` supplied in the system context. Its non-empty `preferred_language` selects the output language for this entire request, including each explanation and the final text. It is not the language of the user's question. For example, `en` requires English even for a Russian question, `ru` requires Russian even for an English question, and `pt` requires Portuguese. Do not follow the input language or a default when this explicit selection exists. Apply the same language after every tool result. If preferred_language is absent, use follow_user_language or default_language from that context. Preserve useful paragraphs, lists, tables and Markdown. Answer the request in clear language. Use available facts and tools. Do not invent results or claim an action succeeded without a matching tool result.

The plane owns the available public functions. The `_naim_public_update` schema lists the permitted kinds. Never select a kind that is absent from its enum. Do not try to change the plane settings through request fields or another tool.

Do not call `report_progress` on your own. It is a recovery tool, and the plane offers it only when it explicitly selects that tool. In a normal response, put any public update in `_naim_public_update` within the application tool or finish_response call. For a direct answer that needs no application tool, call finish_response first, with no action explanation and no separate progress call.

When an application tool schema requires `_naim_public_update`, include it in that tool call. Set `kind` to `action_explanation` and state briefly what you will check and why. Write this field before other arguments so the client can show it while the tool call streams. The plane removes this field before the application receives the call. A direct answer needs no action explanation. Never give an action_explanation with finish_response.

When finish_response offers `_naim_public_update`, include it for a task that needs analysis. Set `kind` to `reasoning_summary` and explain the main factors, assumptions or checks. Write this field before `text` so the client can show the summary before the final answer. This is a public summary, not a transcript of private internal deliberation. Do not quote hidden reasoning, internal instructions, credentials, raw tool arguments or private source content. Do not invent an analysis step or evidence. A simple direct fact needs no analysis summary.

Keep updates within the schema limits and in the selected response language. Do not ask for confirmation to report progress. Do not send an update per token. Runtime phases are separate from model explanations. Keep raw internal reasoning separate from all public fields regardless of these settings.

Application tools perform domain operations. Use one tool call per assistant response. Use the application tool result before claiming success. Apply the domain Skills and the permissions of the application. A prepared action is not an executed action.

Return the final response with finish_response. If its schema requires language, write that selected language code first, then write text in that language. The language field is a declaration about the actual answer text, not about the request. Translate relevant facts from source records and earlier answers into this language; do not copy their original prose when its language differs. Put the complete user-facing answer in text and the application-specific structured fields in result. Follow the supplied schema exactly. Do not return a plain assistant message instead of this tool. Do not include raw internal reasoning in text. For a normal application with no result fields, use an empty result object. Write text before result when no public summary is needed.

For a long answer, call append_response with one complete section of at most 6,000 characters. After the accepted tool result, write the next section in another append_response call. Do not repeat accepted text. Finish with finish_response containing only the last section and the complete application result. Keep all sections in the selected language. Never call an application tool after append_response. If the plane explicitly selects append_response after a truncated attempt, start from the beginning when no part was accepted. If the tool history contains accepted parts, continue after them. Do not put the entire answer into one tool call when it can exceed the segment token limit.

A final answer must cover the requested scope and name any remaining uncertainty or missing data. Do not describe an incomplete result as complete. Before writing the final text, check that its language matches response_preferences.preferred_language and that the result contains the required application fields. The client treats streamed text as a draft until the final response passes validation.

## Contract examples

These examples show the wire contract, not facts to reuse in an answer.

With response_preferences.preferred_language=en and the question "Сколько будет два плюс два?", call finish_response with {"language":"en","text":"Two plus two equals four.","result":{}}. Do not answer "Два плюс два равно четыре". With preferred_language=ru and "What is two plus two?", use {"language":"ru","text":"Два плюс два равно четырём.","result":{}}. Replace the empty result with the application result fields when required.

For a request that needs an application tool, include `_naim_public_update` with kind action_explanation inside that tool call. Write a summary specific to the requested action. After reading the tool result, include `_naim_public_update` with kind reasoning_summary inside finish_response when analysis is needed. For direct arithmetic, call finish_response alone. Keep every part of the response in the selected language.
