const { origin, campusLogin } = require('../../config');
const ble = require('../../utils/ble');
const proto = require('../../utils/proto');

const titles = { open: '蓝牙开门', status: '查看门锁状态', inspect: '校时与巡检', sync: '网关补发凭证',
  activate: '激活主板', unbind: '清除数据并解绑', replace: '更换主板' };
const roles = { student: '学生', user: '普通用户', teacher: '老师', warden: '宿管', technician: '维修人员' };
const configured = /^https:\/\/[a-zA-Z0-9.-]+(:\d+)?$/.test(origin);
const eui = /^[a-f0-9]{16}$/;

function requestError(path, code) {
  let message = '当前授权无法执行此操作，请联系管理员';
  if (code === 401) {
    if (path === 'login') message = '微信授权已失效，请重新登录';
    else if (path === 'exchange') message = '授权码已使用或失效，请重新领取';
    else if (path === 'select' || path === 'grants') message = '登录已失效，请重新登录';
    else message = '授权已到期或设备已变更，请核对最新授权';
  } else if (code === 409 || code === 404) {
    if (path === 'select') message = '授权有变化或工单正在处理，请刷新列表后再试';
    else if (path === 'prepare') message = '备件未通过核验，请核对工单并重新按键搜索';
    else message = '核验未通过或已有指令待确认，请联系管理员核对工单';
  } else if (code === 429) message = '请求太频繁，请稍后重试';
  else if (code >= 500) message = '门禁服务暂时不可用，请稍后再试或联系管理员';
  else if (!code) message = '无法连接门禁服务，请检查校园网';
  return Object.assign(new Error(message), { path, code });
}

function post(path, data, bearer) {
  return new Promise((resolve, reject) => {
    if (!configured) return reject(new Error('请先配置学校的 HTTPS 服务地址'));
    wx.request({
      url: origin + '/mobile/v1/' + path, method: 'POST', data, timeout: 8000,
      header: bearer ? { Authorization: 'Bearer ' + bearer } : {},
      success: ({ statusCode, data: body }) => {
        if (statusCode === 204 && path === 'logout') resolve();
        else if (statusCode === 200 && body && typeof body === 'object') resolve(body);
        else reject(requestError(path, statusCode));
      },
      fail: () => reject(requestError(path, 0)),
    });
  });
}

function wxCode() {
  return new Promise((resolve, reject) => wx.login({
    timeout: 8000, success: res => res.code ? resolve(res.code) : reject(new Error('未取得微信登录凭证')),
    fail: () => reject(new Error('微信登录失败，请重试')),
  }));
}

function labTicket() {
  return new Promise((resolve, reject) => wx.scanCode({
    onlyFromCamera: true, success: res => resolve(res.result.trim()),
    fail: () => reject(new Error('未完成授权扫码')),
  }));
}

function confirm(title, content, confirmText, danger) {
  return new Promise((resolve, reject) => wx.showModal({
    title, content, confirmText, confirmColor: danger ? '#b13627' : '#096c59',
    success: res => resolve(res.confirm), fail: () => reject(new Error('未确认操作')),
  }));
}

function serviceView(action, prepared) {
  if (action === 'open') return ['开门', '打开手机蓝牙，靠近这扇门并轻触门锁键盘。'];
  if (action === 'status') return ['查询状态', '读取平台最近收到的状态，不会开门。'];
  if (action === 'replace' && !prepared) return ['搜索新主板', '给新板通电并短按它的设置键。旧板暂不操作。'];
  if (action === 'replace') return ['核验并解绑旧板', '请先停用旧锁，再短按旧板的室内设置键。'];
  if (action === 'activate') return ['搜索并激活', '安装好主板后，短按室内设置键再搜索。'];
  if (action === 'unbind') return ['搜索并解绑', '确保旧锁停用并有人看管，再短按室内设置键。'];
  return ['搜索现场主板', '核对房间并短按室内设置键，保持手机靠近门锁。'];
}

// Go may emit more than three fractional digits. Older JSCore expects milliseconds.
function deadline(value) {
  if (typeof value !== 'string') return NaN;
  return Date.parse(value.replace(/(\.\d{3})\d+/, '$1'));
}

function localTime(ms, short) {
  const d = new Date(ms);
  const pad = n => ('0' + n).slice(-2);
  const time = [d.getHours(), d.getMinutes(), d.getSeconds()].map(pad).join(':');
  return short ? time : d.getFullYear() + '/' + pad(d.getMonth() + 1) + '/' + pad(d.getDate()) + ' ' + time;
}

function grantView(info) {
  const { id, role, action, lock, room } = info;
  const allowed = role === 'technician' ? ['activate', 'inspect', 'replace', 'unbind', 'sync'] :
    role === 'warden' ? ['open', 'status'] : ['open'];
  const until = deadline(info.valid_to);
  if (!Object.prototype.hasOwnProperty.call(roles, role) || !allowed.includes(action) ||
      !eui.test(lock) || typeof room !== 'string' || !Number.isFinite(until)) {
    throw new Error('授权信息异常，请联系管理员');
  }
  return { id, role, roleName: roles[role], action, lock, room, until, validTo: localTime(until),
    title: titles[action] + (action === 'sync' ? '（' + info.count + ' 条）' : '') };
}

const blank = { action: '', lock: '', room: '', title: '', roleName: '', mode: '', replacement: '',
  expiry: '', validTo: '', pending: false, done: false, status: '', error: false, button: '', hint: '' };
const pageSize = 30;
const signedOut = { user: 0, binding: '', bindingExpiry: '', grants: [], loaded: false, query: '', remaining: 0 };

Page({
  data: Object.assign({ busy: false, configured, campusLogin }, blank, signedOut),
  onShow() {
    this.hidden = false;
    if (!this.data.busy) this.checkExpiry();
  },
  onHide() {
    this.hidden = true;
    this.interrupted = true;
    clearTimeout(this.timer);
  },
  onUnload() {
    this.closed = true;
    clearTimeout(this.timer);
    this.forgetAccount();
    ble.closeAdapter();
  },
  forgetDoor() {
    this.session = this.key = this.receipts = this.preparation = null;
    this.spares = [];
    this.expires = this.scopeUntil = 0;
  },
  forgetAccount() {
    this.forgetDoor();
    this.account = null;
    this.bindingUntil = this.accountUntil = 0;
    this.rows = [];
  },
  reset() {
    this.forgetAccount();
    this.setData(Object.assign({}, blank, signedOut));
    ble.closeAdapter();
  },
  // Only display fields go through setData. Account, session and keys stay in memory.
  checkExpiry() {
    clearTimeout(this.timer);
    if (this.closed || this.hidden) return;
    const now = Date.now();
    if (this.bindingUntil && now >= this.bindingUntil) {
      this.bindingUntil = 0;
      this.setData({ binding: '', bindingExpiry: '', status: '绑定码已过期，请重新登录', error: true });
    }
    // Preserve the exact receipts for a retry even if the account has expired.
    if (!this.data.pending && !this.data.done) {
      if (this.account && now >= this.accountUntil) {
        this.reset();
        this.setData({ status: '登录已到期，请重新登录', error: true });
        return;
      }
      if (this.session && now >= this.scopeUntil) {
        this.forgetDoor();
        this.setData(Object.assign({}, blank, { status: '本次授权已到期，请重新领取', error: true }));
      }
    }
    if (this.expires && now >= this.expires) {
      this.expires = 0;
      this.key = null;
      this.setData({ expiry: '' });
    }
    if (this.rows && this.rows.some(row => row.until <= now)) {
      this.rows = this.rows.filter(row => row.until > now);
      this.filter(this.data.query, this.data.grants.length);
    }
    const times = [this.accountUntil, this.scopeUntil, this.bindingUntil, this.expires];
    if (this.rows) this.rows.forEach(row => times.push(row.until));
    const next = times.reduce((min, t) => t > now && t < min ? t : min, Infinity);
    if (Number.isFinite(next)) {
      this.timer = setTimeout(() => this.checkExpiry(), Math.min(next - now + 20, 2147483647));
    }
  },
  async run(task) {
    if (this.data.busy || this.closed) return;
    this.checkExpiry();
    clearTimeout(this.timer);
    this.setData({ busy: true, status: '', error: false });
    try { await task(); }
    catch (error) {
      if (this.closed) return;
      if (error.code === 401 && this.account && ['select', 'grants'].includes(error.path)) this.reset();
      else if (error.code === 401 && this.session && !this.data.pending) {
        this.forgetDoor();
        this.setData(Object.assign({}, blank));
      }
      this.setData({ error: true, status: error.message || '操作未完成，请重试' });
    } finally {
      if (!this.closed) {
        this.setData({ busy: false });
        this.checkExpiry();
      }
    }
  },
  login() {
    return this.run(async () => {
      if (!configured) throw new Error('请先配置学校的 HTTPS 服务地址');
      if (!campusLogin) {
        const ticket = await labTicket();
        if (!/^[A-Z2-7]{26,64}$/.test(ticket)) throw new Error('请使用后台签发的一次性授权');
        return this.enter(await post('exchange', { ticket }));
      }
      const code = await wxCode();
      if (this.closed) return;
      const info = await post('login', { code });
      if (this.closed) return;
      if (info.binding_code) {
        const until = deadline(info.expires_at);
        if (!/^[A-Za-z0-9]{12}$/.test(info.binding_code) || !(until > Date.now())) throw new Error('绑定码无效，请重试');
        this.bindingUntil = until;
        this.setData({ binding: info.binding_code, bindingExpiry: localTime(until, true) });
        return;
      }
      const until = deadline(info.valid_to);
      if (!info.account || !Number.isInteger(info.user_id) || info.user_id <= 0 || !(until > Date.now())) {
        throw new Error('无效的登录结果，请检查手机时间或联系管理员');
      }
      this.bindingUntil = 0;
      this.account = info.account;
      this.accountUntil = until;
      this.setData({ user: info.user_id, binding: '', bindingExpiry: '' });
      await this.loadGrants(true);
    });
  },
  async loadGrants(autoEnter) {
    if (!this.account) return;
    const info = await post('grants', {}, this.account);
    if (this.closed) return;
    if (!Array.isArray(info.grants)) throw new Error('未取得有效授权列表，请刷新');
    const rows = info.grants.map(grantView).filter(row => row.until > Date.now());
    if (rows.some(row => !row.id)) throw new Error('授权编号缺失，请刷新');
    this.rows = rows;
    this.setData({ loaded: true });
    this.filter(this.data.query);
    // Direct access for the common one-room student case. Never trigger BLE without a tap.
    if (autoEnter && rows.length === 1 && rows[0].action === 'open') await this.select(rows[0]);
  },
  refresh() { return this.run(() => this.loadGrants(false)); },
  search(event) { this.filter(event.detail.value); },
  more() { this.filter(this.data.query, this.data.grants.length + pageSize); },
  filter(query, limit = pageSize) {
    const text = query.trim().toLowerCase();
    const matches = this.rows.filter(row => [row.room, row.title, row.roleName, row.lock].join(' ').toLowerCase().includes(text));
    const grants = matches.slice(0, Math.max(pageSize, limit));
    this.setData({ query, grants, remaining: matches.length - grants.length });
  },
  choose(event) {
    const id = event.currentTarget.dataset.id;
    return this.run(async () => {
      const row = this.rows.find(item => item.id === id);
      if (!row || !this.account) throw new Error('授权已过期，请刷新列表');
      await this.select(row);
    });
  },
  async select(row) {
    const info = await post('select', { id: row.id }, this.account);
    if (row.lock !== info.lock || row.role !== info.role || row.action !== info.action || row.room !== info.room) {
      throw new Error('授权信息已变更，请刷新列表并重新确认');
    }
    await this.enter(info);
  },
  async enter(info) {
    if (this.closed) return;
    if (!info.session) throw new Error('未取得操作授权，请重试');
    this.show(info);
    this.session = info.session;
    if (info.action === 'open') await this.getKey();
  },
  show(info) {
    const row = grantView(info);
    if (row.until <= Date.now()) throw new Error('操作授权已到期，请重新领取');
    this.spares = info.spares || [];
    if (row.action === 'replace' && (!Array.isArray(this.spares) || !this.spares.length ||
        this.spares.some(id => !eui.test(id)) || (info.prepared && !this.spares.includes(info.prepared)))) {
      throw new Error('备件信息有误，请核对工单');
    }
    this.scopeUntil = row.until;
    const [button, hint] = serviceView(row.action, info.prepared);
    this.setData(Object.assign({}, blank, {
      action: row.action, title: row.title, roleName: row.roleName, lock: row.lock, room: row.room,
      mode: info.phone_only ? '仅手机' : '网关联网', validTo: row.validTo, replacement: info.prepared || '', button, hint,
    }));
  },
  back() {
    return this.run(async () => {
      const reload = this.data.done;
      if (this.data.pending && !await confirm('已与管理员核对？', '离开后无法补传当前回执。请先核对现场与后台记录，避免重复下发。', '确认离开', true)) {
        this.setData({ status: '回执待确认，请保持此页面打开。' });
        return;
      }
      this.forgetDoor();
      this.setData(Object.assign({}, blank));
      ble.closeAdapter();
      if (this.account && reload) await this.loadGrants(false);
    });
  },
  logout() {
    if (this.data.pending) return;
    return this.run(async () => {
      const token = this.account;
      this.reset();
      if (!token) return;
      try { await post('logout', {}, token); }
      catch (e) {
        if (e.code !== 401) throw new Error('已清除本机授权，未能确认平台退出，请检查校园网');
      }
    });
  },
  async getKey() {
    const lock = this.data.lock;
    if (this.key && this.expires > Date.now() + 3000) return this.key;
    const key = await post('key', { lock }, this.session);
    if (this.closed || key.lock !== lock || !/^[a-f0-9]{18}$/i.test(key.token_pub) || !/^[a-f0-9]{32}$/i.test(key.phone_key)) {
      throw new Error('钥匙与门锁不匹配，请联系管理员');
    }
    const pub = proto.parsePub(proto.hexToBytes(key.token_pub));
    const expires = pub.validTo * 1000;
    if (pub.flags !== 0 || expires <= Date.now() || expires > this.scopeUntil ||
        (this.account && pub.userId !== this.data.user)) throw new Error('钥匙有效期或身份不符，请核对授权和手机时间');
    this.key = key;
    this.expires = expires;
    this.setData({ expiry: localTime(expires, true) });
    return key;
  },
  requireForeground() {
    if (this.closed || this.hidden || this.interrupted) throw new Error('页面已离开，请回到门前重新操作');
    if (Date.now() >= this.scopeUntil) throw new Error('授权已到期，请重新领取');
  },
  operate() {
    return this.run(async () => {
      const { action, lock } = this.data;
      const progress = status => { if (!this.closed) this.setData({ status }); };
      if (this.receipts) return this.upload();
      if (!action || !this.session || this.data.done) return;
      this.interrupted = false;
      this.requireForeground();
      if (action === 'status') {
        const result = await post('status', { lock }, this.session);
        if (result.lock !== lock) throw new Error('状态与门锁不匹配');
        progress(result.phone_only ? '仅手机模式，无网关实时状态' : (result.link_up ? '网关链路已连接' : '未收到在线确认') +
          (result.battery_mv ? '，最近电压 ' + result.battery_mv + ' mV' : ''));
        return;
      }
      if (action === 'open') {
        const key = await this.getKey();
        this.requireForeground();
        progress('正在寻找门锁，请轻触门锁键盘');
        const device = await ble.findLock(lock, 10000, () => {});
        if (!device) throw new Error('未发现门锁，请轻触键盘后重试');
        this.requireForeground();
        if (Date.now() >= this.expires) throw new Error('钥匙已到期，请联网重试');
        progress('正在验证钥匙');
        const result = await ble.openDoor(device, key, () => {});
        if (!result.verified) throw new Error('未能核实开门结果，请先检查门锁状态');
        if (result.code !== 0) throw new Error(result.text || result.name);
        progress('开门成功');
        return;
      }
      const spare = action === 'replace' && !this.data.replacement;
      if (spare && this.preparation) return this.prepare();
      progress('正在搜索工单范围内的主板');
      const device = await ble.findServiceBoard(spare ? this.spares : [lock]);
      this.requireForeground();
      const danger = !spare && ['replace', 'unbind'].includes(action);
      const accepted = await confirm(danger ? '已拆下或停用旧锁？' : '确认现场主板',
        this.data.room + ' · 主板尾号 ' + device.eui.slice(-8) + (danger
          ? '。将清除凭证、记录、配置和绑定，旧板会恢复体验模式。请确认旧锁已隔离。'
          : '。请确认刚才按下了这扇门内侧的设置键。'),
        danger ? '确认清除' : '核验主板', danger);
      if (!accepted) return progress('已取消，未发送指令');
      this.requireForeground();
      const challenge = await post('field', { lock: device.eui }, this.session);
      if (challenge.lock !== device.eui) throw new Error('现场设备不匹配');
      this.requireForeground();
      progress('正在核验主板身份');
      const proof = await ble.prove(device, challenge, () => {});
      this.requireForeground();
      if (spare) {
        this.preparation = { lock: device.eui, proof };
        return this.prepare();
      }
      const pkg = await post('package', { lock, proof }, this.session);
      if (pkg.lock !== lock) throw new Error('工单设备不符');
      this.requireForeground();
      progress('主板已核验，等待重新连接');
      const confirmed = await ble.findLock(lock, 10000, () => {});
      if (!confirmed || !confirmed.small) throw new Error('连接中断，请核对工单后重试');
      this.requireForeground();
      let receipts;
      try { receipts = await ble.maintain(confirmed, pkg, progress); }
      catch (error) {
        // A write may have succeeded before the connection dropped. The
        // same page must never invite a blind retry of a reset or activation.
        if (!this.closed && ['activate', 'replace', 'unbind'].includes(action)) {
          this.setData({ done: true });
          throw new Error('操作结果未确认，请勿重复下发。请联系管理员核对现场和平台记录。');
        }
        throw error;
      }
      if (this.closed) return;
      this.receipts = receipts;
      this.setData({ pending: true });
      await this.upload();
    });
  },
  async prepare() {
    let res;
    try { res = await post('prepare', this.preparation, this.session); }
    catch (error) {
      // A lost HTTP response can be retried with exactly the same proof.
      if (error.code && error.code < 500) {
        this.preparation = null;
        this.setData({ button: '搜索新主板' });
      } else if (!this.closed) this.setData({ button: '重新确认备件' });
      throw error;
    }
    if (this.closed) return;
    if (res.prepared !== this.preparation.lock) throw new Error('备件确认失败');
    this.preparation = null;
    const [button, hint] = serviceView('replace', true);
    this.setData({ replacement: res.prepared, button, hint, status: '新板已核验，旧板尚未解绑' });
  },
  async upload() {
    this.setData({ status: '平台正在核验回执' });
    const res = await post('receipts', { lock: this.data.lock, relay_up: this.receipts }, this.session);
    if (this.closed) return;
    if (res.sync === 'pending') {
      this.setData({ status: res.total ? '门锁已确认 ' + res.confirmed + ' / ' + res.total + ' 条，请稍后查询' : '正在提交，请稍后查询' });
      return;
    }
    if (res.sync) {
      this.receipts = this.session = null;
      const ok = res.sync === 'ok' && res.completed;
      this.setData({ pending: false, done: true, error: !ok,
        status: ok ? '门锁已确认补发 ' + res.confirmed + ' 条凭证' : '部分操作未确认，请联系宿管核对，勿重复下发' });
      return;
    }
    if (res.completed === false && this.data.action === 'replace' && res.action === 'activate' &&
        res.lock === this.data.replacement && res.role === 'technician') {
      this.show(res);
      this.receipts = null;
      this.setData({ status: '旧板已接受清除指令，请检查复位结果，再安装并激活新板' });
      return;
    }
    if (res.completed !== true) throw new Error('未核实工单进度，请联系管理员并保留回执');
    this.receipts = this.session = null;
    const status = res.battery_mv ? '巡检完成，电池电压 ' + res.battery_mv + ' mV' :
      this.data.action === 'unbind' ? '清除指令已确认，请检查旧板复位并隔离保管' : '门锁已确认，工单完成';
    this.setData({ pending: false, done: true, status });
  },
});
