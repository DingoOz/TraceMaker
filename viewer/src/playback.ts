// SPDX-License-Identifier: GPL-3.0-or-later
// Deterministic playback buffer for live & replay streams: pause, step, and seek to any message index
// by replaying from the most recent `board` snapshot.
import type { Message } from './protocol';

export class PlaybackBuffer {
  private history: Message[] = [];
  private maxMessages: number;
  paused = false;
  cursor = 0;

  constructor(maxMessages = 200_000) {
    this.maxMessages = maxMessages;
  }

  get total(): number {
    return this.history.length;
  }

  atLive(): boolean {
    return this.cursor >= this.history.length;
  }

  /** Appends incoming messages. Returns the messages that should be applied right now (when live & unpaused). */
  push(msgs: Message[]): Message[] {
    if (!msgs.length) return [];
    let lastBoard = -1;
    for (let i = msgs.length - 1; i >= 0; i--) {
      if (msgs[i].type === 'board') {
        lastBoard = i;
        break;
      }
    }
    if (lastBoard >= 0) {
      const slice = msgs.slice(lastBoard);
      this.history = slice.slice(-this.maxMessages);
      if (!this.paused) {
        this.cursor = this.history.length;
        return this.history;
      }
      this.cursor = Math.min(1, this.history.length);
      return this.history.slice(0, this.cursor);
    }

    const wasLive = this.atLive();
    for (const m of msgs) {
      if (this.history.length >= this.maxMessages) {
        // Keep the initial `board` snapshot at index 0 and drop oldest post-snapshot messages.
        if (this.history.length > 1) {
          this.history.splice(1, 1);
          if (this.cursor > 1) this.cursor--;
        }
      }
      this.history.push(m);
    }

    if (!this.paused && wasLive) {
      this.cursor = this.history.length;
      return msgs;
    }
    return [];
  }

  /** Toggles pause/play. When resuming while behind live, returns the catch-up slice up to the live tip. */
  togglePause(): Message[] {
    this.paused = !this.paused;
    if (!this.paused && !this.atLive()) {
      const slice = this.history.slice(this.cursor);
      this.cursor = this.history.length;
      return slice;
    }
    return [];
  }

  /** Pauses (if needed) and advances by `count` messages, returning the delta to apply. */
  step(count = 1): Message[] {
    this.paused = true;
    if (count <= 0 || this.cursor >= this.history.length) return [];
    const next = Math.min(this.history.length, this.cursor + count);
    const slice = this.history.slice(this.cursor, next);
    this.cursor = next;
    return slice;
  }

  /** Pauses and returns the full message slice [0, target) needed to rebuild the scene at `target`. */
  seek(target: number): Message[] {
    this.paused = true;
    if (!this.history.length) {
      this.cursor = 0;
      return [];
    }
    const clamped = Math.max(1, Math.min(this.history.length, Math.round(target)));
    this.cursor = clamped;
    return this.history.slice(0, clamped);
  }
}
