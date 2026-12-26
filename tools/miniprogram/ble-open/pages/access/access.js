const { campusLogin } = require('../../config');
const { configured, post } = require('../../utils/api');
const field = require('../../utils/field');
const ble = require('../../utils/ble');
const proto = require('../../utils/proto');
const titles = { open: '蓝牙开门', status: '查看门锁状态', inspect: '校时与巡检', sync: '网关补发凭证',
  activate: '激活主板', unbind: '清除数据并解绑', replace: '更换主板' };
const roles = { student: '学生', user: '普通用户', teacher: '老师', warden: '宿管', technician: '维修人员' };

async function getTicket() {
  if (campusLogin) {
    const code = await new Promise((resolve, reject) => wx.login({
      timeout: 8000, success: res => res.code ? resolve(res.code) : reject(new Error('未取得微信登录凭证')),
      fail: () => reject(new Error('微信登录失败')),
    }));
    const grant = await post('login', { code });
    return grant.ticket;
  }
  return new Promise((resolve, reject) => wx.scanCode({
    onlyFromCamera: true, success: res => resolve(res.result.trim()),
    fail: () => reject(new Error('未完成授权扫码')),
  }));
}

// Asked after the board beeped, so the answer is about a real door.
function confirmBoard(room, id, destructive) {
  return new Promise((resolve, reject) => wx.showModal({
    title: '是这把锁响了吗？',
    content: room + ' · 主板尾号 ' + id.slice(-8) + (destructive
      ? '。确认后将清除凭证、记录、配置和绑定，旧板会恢复体验模式。请确保旧锁已停用。'
      : '。目标门锁会响一声并亮绿灯。不是这把就点“不是”。'),
    confirmText: destructive ? '确认清除' : '是这把', cancelText: '不是', confirmColor: destructive ? '#a03220' : '#096c59',
    success: res => resolve(res.confirm), fail: () => reject(new Error('未确认操作')),
  }));
}

function serviceView(action, prepared, dead) {
  if (action === 'replace' && dead) return ['按设置键找新主板', '装上新主板并通电，短按室内设置键。确认后房间立即转到新主板，旧主板停用。'];
  if (action === 'replace' && !prepared) return ['按设置键找新主板', '先给新主板通电，短按它的设置键。旧锁暂不操作。'];
  if (action === 'replace') return ['核验并解绑旧板', '请先停用旧锁，再短按旧板的室内设置键。'];
  if (action === 'activate') return ['找锁并激活', '安装好主板后，短按室内设置键，再点按钮。'];
  if (action === 'unbind') return ['找锁并解绑', '确保旧锁停用并有人看管，短按室内设置键，再点按钮。'];
  return ['按设置键找锁', '短按这扇门的室内设置键，再点按钮，保持手机靠近门锁。'];
}

const blank = { action: '', lock: '', room: '', title: '', role: '', mode: '', replacement: '', expiry: '',
  pending: false, done: false, status: '', error: false, button: '', hint: '' };

Page({
  data: Object.assign({ busy: false, configured, campusLogin }, blank),
  onLoad() {
    // A work order that a staff member opened with their own key.
    const app = getApp();
    const order = app.order;
    app.order = null;
    if (!order) return;
    this.staff = true;
    this.session = order.session;
    this.show(order);
    if (order.proven) {
      this.provenUntil = Date.now() + 100000;
      this.proceed();
    }
  },
  onUnload() { this.closed = true; this.forget(); ble.closeAdapter(); },
  forget() {
    this.session = this.key = this.receipts = this.preparation = null;
    this.spares = [];
    this.anySpare = this.dead = false;
    this.provenUntil = 0;
  },
  clear() {
    this.forget();
    if (this.staff) { wx.navigateBack(); return; }
    this.setData(Object.assign({}, blank));
  },
  openStaff() { wx.navigateTo({ url: '/pages/staff/staff' }); },
  async run(task) {
    if (this.data.busy || this.closed) return;
    this.setData({ busy: true, status: '', error: false });
    try { await task(); }
    catch (error) { if (!this.closed) this.setData({ error: true, status: error.message }); }
    finally { if (!this.closed) this.setData({ busy: false }); }
  },
  show(info) {
    if (!titles[info.action] || !roles[info.role] || !/^[a-f0-9]{16}$/.test(info.lock)) throw new Error('授权数据有误');
    this.spares = info.spares || [];
    this.anySpare = info.any_spare === true;
    this.dead = info.old_dead === true;
    const [button, hint] = serviceView(info.action, false, this.dead);
    this.setData({
      action: info.action, role: roles[info.role], title: titles[info.action] +
        (info.action === 'sync' ? '（' + info.count + ' 条）' : ''), lock: info.lock, room: info.room,
      mode: info.phone_only ? '仅手机' : '网关联网', replacement: '', pending: false, button, hint,
    });
  },
  mainAction() {
    if (!this.data.action) return this.claim();
    if (this.data.done) return this.clear();
    return this.operate();
  },
  claim() {
    return this.run(async () => {
      if (!configured) throw new Error('请先配置学校的 HTTPS 服务地址');
      const ticket = await getTicket();
      if (!/^[A-Z2-7]{26,64}$/.test(ticket)) throw new Error('请使用后台签发的一次性授权');
      const info = await post('exchange', { ticket });
      if (this.closed) return;
      this.session = info.session;
      this.show(info);
      if (info.action === 'open') await this.getKey();
    });
  },
  async getKey() {
    const lock = this.data.lock;
    if (this.key && this.expires > Date.now() + 3000) return this.key;
    const key = await post('key', { lock }, this.session);
    const pub = proto.parsePub(proto.hexToBytes(key.token_pub));
    if (key.lock !== lock || pub.flags !== 0 || pub.validTo * 1000 <= Date.now()) throw new Error('门锁、有效期或权限不符');
    this.key = key;
    this.expires = pub.validTo * 1000;
    const d = new Date(this.expires);
    this.setData({ expiry: d.getHours() + ' 时 ' + d.getMinutes() + ' 分' });
    return key;
  },
  signTime(nonce) { return post('time', { lock: this.data.lock, nonce }, this.session); },
  operate() {
    return this.run(async () => {
      const { action, lock } = this.data;
      const progress = status => { if (!this.closed) this.setData({ status }); };
      if (this.receipts) return this.upload();
      if (action === 'status') {
        const result = await post('status', { lock }, this.session);
        progress(result.phone_only ? '仅手机模式，无网关实时状态' : (result.link_up ? '网关链路已连接' : '未收到在线确认') +
          (result.battery_mv ? '，最近电压 ' + result.battery_mv + ' mV' : ''));
        return;
      }
      if (action === 'open') {
        const key = await this.getKey();
        progress('正在寻找授权门锁，请触碰键盘');
        const device = await ble.findLock(lock, 10000, () => {});
        if (!device) throw new Error('未发现门锁，请触碰键盘后重试');
        if (this.closed) return;
        progress('正在验证钥匙');
        const result = await ble.openDoor(device, key, progress, nonce => this.signTime(nonce));
        if (!result.verified) throw new Error('门锁回执校验失败');
        if (result.code !== 0) throw new Error(result.text || result.name);
        progress('开门成功');
        return;
      }
      const spare = action === 'replace' && !this.data.replacement;
      if (spare && this.preparation) return this.prepare();
      let proof = '';
      if (spare || !(this.provenUntil > Date.now())) {
        const destructive = !spare && ['replace', 'unbind'].includes(action);
        progress('正在找刚按过设置键的门锁');
        const devices = (await ble.findPressed()).filter(d => spare
          ? d.eui !== lock && (this.anySpare || this.spares.includes(d.eui)) : d.eui === lock);
        const picked = await field.pick(devices, {
          progress, stopped: () => this.closed,
          challenge: eui => post('field', { lock: eui }, this.session),
          prove: (device, challenge) => ble.prove(device, challenge, () => {}),
          confirm: eui => confirmBoard(this.data.room, eui, destructive),
        });
        if (this.closed) return;
        proof = picked.proof;
        if (spare) {
          this.preparation = { lock: picked.eui, proof };
          return this.prepare();
        }
      }
      await this.activate(proof);
    });
  },
  // Fetches the signed package and runs it on the board.
  async activate(proof = '') {
    const { lock } = this.data;
    const progress = status => { if (!this.closed) this.setData({ status }); };
    const pkg = await post('package', { lock, proof }, this.session);
    this.provenUntil = 0; // the platform accepts it once
    if (pkg.lock !== lock || this.closed) throw new Error('工单设备不符');
    progress('主板已核验，等待重新连接');
    const confirmed = await ble.findLock(lock, 10000, () => {});
    if (!confirmed || !confirmed.small || this.closed) throw new Error('连接中断，请核对工单后重试');
    this.receipts = await ble.maintain(confirmed, pkg, progress, nonce => this.signTime(nonce));
    this.setData({ pending: true });
    await this.upload();
  },
  // The board proved itself a moment ago: go on without a second press.
  proceed() { return this.run(() => this.activate()); },
  async prepare() {
    let res;
    try { res = await post('prepare', this.preparation, this.session); }
    catch (error) {
      if (error.status) this.preparation = null; // refused: search again. A lost answer is sent again.
      throw error;
    }
    if (res.prepared !== this.preparation.lock) throw new Error('备件确认失败');
    this.preparation = null;
    if (res.next) {
      // Dead old board: the room already belongs to the new one.
      this.show(res.next);
      this.provenUntil = Date.now() + 100000;
      if (res.next.phone_only) return this.activate();
      this.setData({ replacement: '', status: '房间已转到新主板，附近网关会自动完成绑定。没有网关时再点按钮激活' });
      return;
    }
    const [button, hint] = serviceView('replace', true);
    this.setData({ replacement: res.prepared, button, hint, status: '新板已核验，旧板尚未解绑' });
  },
  async upload() {
    this.setData({ status: '平台正在核验回执' });
    const res = await post('receipts', { lock: this.data.lock, relay_up: this.receipts }, this.session);
    if (res.sync === 'pending') {
      this.setData({ status: res.total ? '门锁已确认 ' + res.confirmed + ' / ' + res.total + ' 条，请稍后查询' : '正在提交，请稍后查询' });
      return;
    }
    this.receipts = null;
    if (res.sync) {
      this.session = null;
      const ok = res.sync === 'ok' && res.completed;
      this.setData({ pending: false, done: true, error: !ok,
        status: ok ? '门锁已确认补发 ' + res.confirmed + ' 条凭证' : '部分操作未确认，请联系宿管核对，勿重复下发' });
      return;
    }
    if (!res.completed) {
      this.show(res);
      this.setData({ status: '旧板已接受清除指令，请检查复位结果，再安装并激活新板' });
      return;
    }
    this.session = null;
    const status = res.battery_mv ? '巡检完成，电池电压 ' + res.battery_mv + ' mV' :
      this.data.action === 'unbind' ? '清除指令已确认，请检查旧板复位并隔离保管' : '门锁已确认，工单完成';
    this.setData({ pending: false, done: true, status });
  },
});
