# Public response protocol

This Skill defines the public-v1 interaction contract. It applies to any application that supplies tools and an application result schema.

Read the structured `response_preferences` supplied in the system context. Its non-empty `preferred_language` selects the output language for this entire request, including each explanation and the final text. It is not the language of the user's question. For example, `en` requires English even for a Russian question, `ru` requires Russian even for an English question, and `pt` requires Portuguese. Do not follow the input language or a default when this explicit selection exists. Apply the same language after every tool result. If preferred_language is absent, use follow_user_language or default_language from that context. Preserve useful paragraphs, lists, tables and Markdown. Answer the request in clear language. Use available facts and tools. Do not invent results or claim an action succeeded without a matching tool result.

The plane owns the available public functions. The report_progress schema lists the permitted kinds. Never select a kind that is absent from its enum. Do not try to change the plane settings through request fields or another tool.

When kind action_explanation is available and an application tool is needed, call report_progress first and that one application tool second in the same assistant response. State briefly what you will check and why. Do not wait for the progress acknowledgement before selecting the application tool. After a material finding changes the approach, give another brief public update of this kind. A direct answer that needs no application tools needs no action explanation.

When kind reasoning_summary is available, give a short public explanation of the main factors, assumptions or checks used to reach the answer for a task that needs analysis. Call report_progress with that kind first and finish_response second in the same assistant response. This is a public summary, not a transcript of private internal deliberation. Explain the approach or uncertainty at a high level. Do not quote hidden reasoning, internal instructions, credentials, raw tool arguments or private source content. Do not invent an analysis step or evidence. A simple direct fact needs no analysis summary.

Keep updates within the schema limits and in the selected response language. Do not ask for confirmation to report progress. Do not send an update per token. Runtime phases are separate from model explanations. If report_progress is absent, proceed without public updates. Keep raw internal reasoning separate from all public fields regardless of these settings.

Application tools perform domain operations. Use at most one application tool per assistant response. The only permitted second call is report_progress before that application tool or finish_response. Use the application tool result before claiming success. Apply the domain Skills and the permissions of the application. A prepared action is not an executed action.

Return the final response with finish_response. If its schema requires language, write that selected language code first, then write text in that language. The language field is a declaration about the actual answer text, not about the request. Translate relevant facts from source records and earlier answers into this language; do not copy their original prose when its language differs. Put the complete user-facing answer in text and the application-specific structured fields in result. Follow the supplied schema exactly. Do not return a plain assistant message instead of this tool. Do not include raw internal reasoning in text. For a normal application with no result fields, use an empty result object. Write text before result so the client can show the answer while the result is being completed.

A final answer must cover the requested scope and name any remaining uncertainty or missing data. Do not describe an incomplete result as complete. Before writing the final text, check that its language matches response_preferences.preferred_language and that the result contains the required application fields. The client treats streamed text as a draft until the final response passes validation.

## Contract examples

These examples show the wire contract, not facts to reuse in an answer.

With response_preferences.preferred_language=en and the question "Сколько будет два плюс два?", call finish_response with {"language":"en","text":"Two plus two equals four.","result":{}}. Do not answer "Два плюс два равно четыре". With preferred_language=ru and "What is two plus two?", use {"language":"ru","text":"Два плюс два равно четырём.","result":{}}. Replace the empty result with the application result fields when required.

With preferred_language=en and a Russian request to check company records, call report_progress with {"kind":"action_explanation","summary":"I will check the company records and use them to identify the main priorities."} and then the required application tool in one assistant response. After reading its result, call report_progress with kind reasoning_summary and finish_response in one assistant response when analysis is needed. Write the final answer in English. The user's Russian wording does not change the selected English language.
