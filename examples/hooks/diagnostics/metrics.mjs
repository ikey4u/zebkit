// Count live contexts within this renderer since the latest configuration.
const frames = new Set();
const workers = new Set();

export function onContext(event, id) {
  const live = event.startsWith("worker.") ? workers : frames;
  if (event.endsWith(".created")) live.add(id);
  else live.delete(id);
  return live.size;
}
