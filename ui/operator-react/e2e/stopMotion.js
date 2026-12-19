// Stops the motion of the page before an accessibility scan. The scan reads the
// text and the background of an element at different moments, so it can mix the
// colours of two phases of a blinking lamp.
export async function stopMotion(page) {
  await page.emulateMedia({ reducedMotion: "reduce" });
  // With reduced motion each change of a colour is a very short transition. It
  // goes from an element to its children one frame after the other.
  await page.waitForFunction(() => document.getAnimations().every(({ playState }) => playState !== "running"));
}
