import test from 'node:test';
import assert from 'node:assert/strict';
import {
  ChannelId,
  computeCodedDimensions,
  decodeMbpHeader,
  encodeMbpHeader,
  MBP_HEADER_LEN,
} from './protocol.ts';

test('MBP/1 header roundtrip matches Rust 16-byte LE layout', () => {
  const raw = encodeMbpHeader(ChannelId.Camera, 0x01, 0x05, 1337, 16384);
  assert.equal(raw.byteLength, MBP_HEADER_LEN);
  const parsed = decodeMbpHeader(raw);
  assert.equal(parsed.version, 1);
  assert.equal(parsed.flags, 0x05);
  assert.equal(parsed.channel, ChannelId.Camera);
  assert.equal(parsed.msgType, 1);
  assert.equal(parsed.sequence, 1337);
  assert.equal(parsed.payloadLen, 16384);
});

test('decodeMbpHeader rejects bad magic bytes', () => {
  const raw = encodeMbpHeader(ChannelId.Control, 1, 0, 0, 0);
  raw[0] = 0x00;
  assert.throws(() => decodeMbpHeader(raw), /Bad magic/);
});

test('computeCodedDimensions pads 854x480 without silently cropping visible pixels', () => {
  const d = computeCodedDimensions(854, 480, 16, 16);
  assert.equal(d.visibleWidth, 854);
  assert.equal(d.visibleHeight, 480);
  assert.equal(d.codedWidth, 864);
  assert.equal(d.codedHeight, 480);
  assert.equal(d.cropRight, 10);
  assert.equal(d.cropBottom, 0);

  const d720 = computeCodedDimensions(1280, 720, 16, 16);
  assert.equal(d720.codedWidth, 1280);
  assert.equal(d720.codedHeight, 720);
  assert.equal(d720.cropRight, 0);
  assert.equal(d720.cropBottom, 0);
});
