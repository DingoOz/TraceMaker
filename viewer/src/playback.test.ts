// SPDX-License-Identifier: GPL-3.0-or-later
// Run: node --test src/playback.test.ts
import test from 'node:test';
import assert from 'node:assert/strict';
import { PlaybackBuffer } from './playback.ts';
import type { Message } from './protocol.ts';

const boardMsg = (name: string): Message => ({
  type: 'board',
  name,
  origin: [0, 0],
  bbox: [0, 0, 10, 10],
  layers: ['F.Cu', 'B.Cu'],
  nets: ['', 'SIG'],
  outline: [],
  footprints: [],
  pads: [],
  tracks: [],
  vias: [],
  zones: [],
  ratsnest: [],
});

const trackMsg = (id: number): Message => ({
  type: 'track_add',
  id,
  a: [0, 0],
  b: [1, 0],
  width: 200000,
  layer: 0,
  net: 1,
});

test('passes messages live when unpaused and buffers when paused', () => {
  const pb = new PlaybackBuffer();
  const out1 = pb.push([boardMsg('b1'), trackMsg(1)]);
  assert.equal(out1.length, 2);
  assert.equal(pb.cursor, 2);
  assert.equal(pb.total, 2);
  assert.equal(pb.atLive(), true);

  pb.togglePause();
  assert.equal(pb.paused, true);
  assert.deepEqual(pb.push([trackMsg(2), trackMsg(3)]), []);
  assert.equal(pb.cursor, 2);
  assert.equal(pb.total, 4);
  assert.equal(pb.atLive(), false);

  const step1 = pb.step(1);
  assert.equal(step1.length, 1);
  assert.equal((step1[0] as { id: number }).id, 2);
  assert.equal(pb.cursor, 3);

  const catchup = pb.togglePause();
  assert.equal(pb.paused, false);
  assert.equal(catchup.length, 1);
  assert.equal((catchup[0] as { id: number }).id, 3);
  assert.equal(pb.atLive(), true);
});

test('seek clamps to [1, total] and resets on a new board snapshot', () => {
  const pb = new PlaybackBuffer();
  pb.push([boardMsg('b1'), trackMsg(1), trackMsg(2), trackMsg(3)]);
  const s = pb.seek(2);
  assert.equal(pb.paused, true);
  assert.equal(pb.cursor, 2);
  assert.equal(s.length, 2);
  assert.equal(s[0].type, 'board');

  const s0 = pb.seek(0);
  assert.equal(pb.cursor, 1);
  assert.equal(s0.length, 1);

  const reset = pb.push([boardMsg('b2')]);
  assert.equal(pb.total, 1);
  assert.equal(pb.cursor, 1);
  assert.equal((reset[0] as { name: string }).name, 'b2');
});
