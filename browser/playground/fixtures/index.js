import { counterFixture } from "./counter.js";
import { infiniteGuestFixture } from "./infinite_guest.js";
import { modalDiagnosticFixture } from "./modal_diagnostic.js";

export const PLAYGROUND_FIXTURES = Object.freeze([
  counterFixture,
  modalDiagnosticFixture,
  infiniteGuestFixture,
]);

export const DEFAULT_FIXTURE_ID = counterFixture.id;

export function getFixtureById(id) {
  return PLAYGROUND_FIXTURES.find((fixture) => fixture.id === id) ?? null;
}

export function getFixtureOptions() {
  return PLAYGROUND_FIXTURES.map(({ id, label, summary }) => ({
    id,
    label,
    summary,
  }));
}
