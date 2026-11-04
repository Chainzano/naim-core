export const ACTIVITY_HISTORY_LIMIT = 2048;
export function appendActivity(history, incoming, stream) {
  const previous =
    history.length && history[0].stream_id !== stream ? [] : history;
  return [
    ...new Map(
      [...previous, ...incoming].map((event) => [
        `${event.stream_id}:${event.sequence}`,
        event,
      ]),
    ).values(),
  ]
    .sort((a, b) => a.sequence - b.sequence)
    .slice(-ACTIVITY_HISTORY_LIMIT);
}
export function activityEffects(events, ids, relations) {
  let unloaded = 0;
  const effects = [];
  for (const event of events) {
    if (event.origin !== "model_retrieval") continue;
    if (
      ["node.read", "node.matched", "context.included"].includes(event.type)
    ) {
      if (!ids.has(event.block_id)) unloaded++;
      else
        effects.push({
          kind: event.type === "context.included" ? "included" : "node",
          id: event.block_id,
          event,
        });
    } else if (event.type === "edge.traversed") {
      if (
        !ids.has(event.from_block_id) ||
        !ids.has(event.to_block_id) ||
        (relations && !relations.has(event.relation_id))
      )
        unloaded++;
      else
        effects.push({
          kind: "edge",
          source: event.from_block_id,
          target: event.to_block_id,
          event,
        });
    }
  }
  return {
    effects: effects.slice(-256),
    unloaded,
    aggregated: Math.max(0, effects.length - 256),
  };
}
