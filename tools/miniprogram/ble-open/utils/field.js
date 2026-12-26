// Which of the boards that announce a fresh button press is the one at this
// door? Signal strength only decides who is asked first. The board signs a
// challenge of the platform, beeps and lights green, and the person at the
// door answers. Nothing is registered before that.
async function pick(devices, { challenge, prove, confirm, progress, stopped = () => false }) {
  if (!devices.length) throw new Error('没有找到门锁。请短按这扇门的室内设置键，一分钟内再点一次');
  let asked = 0;
  let last = null;
  for (const device of devices) {
    if (stopped()) throw new Error('已取消');
    let proof;
    try {
      progress('正在让第 ' + (asked + 1) + ' 把锁响一声');
      const question = await challenge(device.eui);
      if (question.lock !== device.eui) throw new Error('现场设备不匹配');
      proof = await prove(device, question);
    } catch (error) {
      if (error.status === 401) throw error; // the grant is gone, not the board
      last = error; // not in this work order, or out of reach
      continue;
    }
    asked++;
    if (await confirm(device.eui)) return { eui: device.eui, device, proof };
  }
  if (asked) throw new Error('附近按过设置键的锁都不是这把。请再按一次这扇门的设置键，靠近后重试');
  throw last;
}

module.exports = { pick };
