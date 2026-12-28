/**
 * Wire-compatible MBP/1 header constants & codec helpers mirrored from `crates/protocol`.
 * Pure logic with zero Node/DOM dependencies so unit tests run directly under `node --test`.
 */
export const MBP_MAGIC_0 = 0x4d;
export const MBP_MAGIC_1 = 0x42;
export const MBP_VERSION = 0x01;
export const MBP_HEADER_LEN = 16;

export const ChannelId = {
  Control: 0x00,
  Display: 0x01,
  Camera: 0x02,
  Audio: 0x03,
  Telemetry: 0x04,
} as const;

export interface CodedVideoDimensions {
  visibleWidth: number;
  visibleHeight: number;
  codedWidth: number;
  codedHeight: number;
  cropRight: number;
  cropBottom: number;
}

/**
 * Pads dimensions UP to hardware codec alignment without silently cropping visible pixels.
 * E.g. 854x480 with 16x16 alignment -> coded 864x480, visible 854x480, cropRight=10.
 */
export function computeCodedDimensions(
  visibleWidth: number,
  visibleHeight: number,
  widthAlignment: number,
  heightAlignment: number,
): CodedVideoDimensions {
  const wAlign = Math.max(1, Math.floor(widthAlignment));
  const hAlign = Math.max(1, Math.floor(heightAlignment));
  const codedWidth = Math.ceil(visibleWidth / wAlign) * wAlign;
  const codedHeight = Math.ceil(visibleHeight / hAlign) * hAlign;
  return {
    visibleWidth,
    visibleHeight,
    codedWidth,
    codedHeight,
    cropRight: codedWidth - visibleWidth,
    cropBottom: codedHeight - visibleHeight,
  };
}

export function encodeMbpHeader(
  channel: number,
  msgType: number,
  flags: number,
  sequence: number,
  payloadLen: number,
): Uint8Array {
  const buf = new Uint8Array(MBP_HEADER_LEN);
  const view = new DataView(buf.buffer);
  buf[0] = MBP_MAGIC_0;
  buf[1] = MBP_MAGIC_1;
  buf[2] = MBP_VERSION;
  buf[3] = flags & 0xff;
  buf[4] = channel & 0xff;
  buf[5] = msgType & 0xff;
  view.setUint16(6, 0, true);
  view.setUint32(8, sequence >>> 0, true);
  view.setUint32(12, payloadLen >>> 0, true);
  return buf;
}

export function decodeMbpHeader(buf: Uint8Array): {
  version: number;
  flags: number;
  channel: number;
  msgType: number;
  sequence: number;
  payloadLen: number;
} {
  if (buf.byteLength < MBP_HEADER_LEN) {
    throw new Error(`Incomplete header: ${buf.byteLength}`);
  }
  if (buf[0] !== MBP_MAGIC_0 || buf[1] !== MBP_MAGIC_1) {
    throw new Error(`Bad magic: ${buf[0].toString(16)}, ${buf[1].toString(16)}`);
  }
  if (buf[2] !== MBP_VERSION) {
    throw new Error(`Unsupported version: ${buf[2]}`);
  }
  const view = new DataView(buf.buffer, buf.byteOffset, MBP_HEADER_LEN);
  return {
    version: buf[2],
    flags: buf[3],
    channel: buf[4],
    msgType: buf[5],
    sequence: view.getUint32(8, true),
    payloadLen: view.getUint32(12, true),
  };
}
