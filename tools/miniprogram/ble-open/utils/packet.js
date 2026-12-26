// One logical message at a time. Wait for a notification after every write.
// A write timeout leaves the execution result unknown. Never replay OPEN.
const PART = 9;
const NEXT = 10;
const SIZE = 16;
const invalid = () => new Error('蓝牙分包序号或长度异常，请重新连接');

async function exchange(send, data, id, small, capacity) {
  if (!data.length || data.length > 128) throw invalid();
  // A short RELAY_DOWN (e.g. STATUS) can have a long RELAY_UP.
  // Give it a transfer ID so the lock also segments the reply.
  if (!small || (data.length <= 20 && data[0] !== 5)) {
    if (data.length > capacity) throw new Error('本次蓝牙连接容量不足，请更新门锁固件');
    return send(data);
  }
  if (id < 1 || id > 255) throw invalid();
  let reply;
  for (let start = 0; start < data.length; start += SIZE) {
    const end = Math.min(start + SIZE, data.length);
    const frame = new Uint8Array(4 + end - start);
    frame.set([PART, id, start, data.length]);
    frame.set(data.subarray(start, end), 4);
    reply = await send(frame);
    if (end < data.length && (reply.length !== 3 || reply[0] !== NEXT || reply[1] !== id || reply[2] !== end)) {
      throw invalid();
    }
  }
  if (reply[0] !== PART) {
    if (!reply.length || reply.length > 20 || reply[0] === NEXT) throw invalid();
    return reply;
  }
  const total = reply[3];
  if (!total || total > 128) throw invalid();
  const out = new Uint8Array(total);
  for (let start = 0; start < total; start += SIZE) {
    if (start) reply = await send(Uint8Array.of(NEXT, id, start));
    if (reply[0] !== PART || reply[1] !== id || reply[2] !== start || reply[3] !== total ||
        reply.length !== 4 + Math.min(SIZE, total - start)) throw invalid();
    out.set(reply.subarray(4), start);
  }
  return out;
}

module.exports = { exchange };
