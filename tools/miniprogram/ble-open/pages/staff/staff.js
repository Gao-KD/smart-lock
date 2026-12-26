// Installing and repairing with the staff member's own key. No labels: the
// person picks a room here, presses the setting button inside the door, and
// confirms which lock beeped. The key can be withdrawn on the platform.
const { configured, request } = require('../../utils/api');
const ble = require('../../utils/ble');
const field = require('../../utils/field');

const KEY = 'staff-key';
const PLACE = 'staff-place';
const ALL = [
  { id: 'install', name: '安装门锁', desc: '新门锁登记到房间', roles: ['installer', 'technician', 'operator'] },
  { id: 'replace', name: '更换主板', desc: '只换主板，外壳和前面板可以留用', roles: ['technician', 'operator'] },
  { id: 'panel', name: '更换前面板', desc: '指纹和人脸要重新录入', roles: ['technician', 'operator'] },
  { id: 'inspect', name: '校时与巡检', desc: '检查时间和电量', roles: ['installer', 'technician', 'operator'] },
  { id: 'activate', name: '激活', desc: '已登记但还没有绑定的门锁', roles: ['installer', 'technician', 'operator'] },
  { id: 'unbind', name: '拆除门锁', desc: '清除数据并退出房间', roles: ['technician', 'operator'] },
];
const STATES = { registered: '未安装', installed: '等待绑定', assigned: '等待绑定', binding: '正在绑定', bound: '使用中' };

const ask = (title, content, confirmText, cancelText = '取消', danger = false) => new Promise((resolve, reject) => wx.showModal({
  title, content, confirmText, cancelText, confirmColor: danger ? '#a03220' : '#096c59',
  success: res => resolve(res.confirm), fail: () => reject(new Error('未确认操作')),
}));

Page({
  data: { configured, busy: false, status: '', error: false, name: '', actions: [], action: '', title: '',
    typed: '', building: '', floor: '', room: '', phoneOnly: false,
    query: '', rooms: [], more: false, picked: null, oldDead: false, reason: '', keepPanel: true },

  onLoad() {
    this.key = wx.getStorageSync(KEY) || '';
    const place = wx.getStorageSync(PLACE) || {};
    this.setData({ building: place.building || '', floor: place.floor || '' });
    if (this.key) this.login();
  },
  onShow() { if (this.data.action && this.data.action !== 'install') this.back(); },
  onUnload() { this.closed = true; ble.closeAdapter(); },

  async run(task) {
    if (this.data.busy || this.closed) return;
    this.setData({ busy: true, status: '', error: false });
    try { await task(); }
    catch (error) {
      if (error.status === 401) this.forget('密钥无效或已停用，请向管理员领取');
      else if (!this.closed) this.setData({ error: true, status: error.message });
    } finally { if (!this.closed) this.setData({ busy: false }); }
  },
  api(method, path, data) { return request(method, path, data, this.key); },
  input(e) { this.setData({ [e.currentTarget.dataset.field]: e.detail.value }); },
  toggle(e) { this.setData({ [e.currentTarget.dataset.field]: e.detail.value }); },

  login() {
    return this.run(async () => {
      const key = this.key || this.data.typed.trim();
      if (key.length < 32) throw new Error('请输入管理员发放的完整密钥');
      this.key = key;
      const me = await this.api('GET', '/mobile/v1/staff/me');
      wx.setStorageSync(KEY, key);
      this.setData({ name: me.name, typed: '', actions: ALL.filter(a => a.roles.includes(me.role)) });
    });
  },
  forget(message) {
    this.key = '';
    wx.removeStorageSync(KEY);
    this.setData({ name: '', actions: [], action: '', typed: '', error: true, status: message });
  },
  logout() { this.forget('已清除本机密钥'); this.setData({ error: false }); },

  choose(e) {
    const action = ALL.find(a => a.id === e.currentTarget.dataset.id);
    this.setData({ action: action.id, title: action.name, picked: null, query: '', oldDead: false, reason: '',
      keepPanel: true, status: '', error: false, rooms: [], more: false });
    if (action.id !== 'install') this.loadRooms();
  },
  back() { this.setData({ action: '', title: '', picked: null, status: '', error: false }); },

  loadRooms() {
    return this.run(async () => {
      this.all = await this.api('GET', '/mobile/v1/staff/rooms');
      this.filter();
    });
  },
  search(e) { this.setData({ query: e.detail.value }); this.filter(); },
  filter() {
    const words = this.data.query.trim().toLowerCase().split(/\s+/).filter(Boolean);
    const waiting = this.data.action === 'activate';
    const found = (this.all || []).filter(r => {
      const text = (r.building + ' ' + r.room).toLowerCase();
      return (waiting ? r.state !== 'bound' : true) && words.every(w => text.includes(w));
    });
    this.setData({ more: found.length > 40, rooms: found.slice(0, 40).map(r =>
      Object.assign({ label: r.building + ' ' + r.room, note: STATES[r.state] || r.state }, r)) });
  },
  pickRoom(e) { this.setData({ picked: this.data.rooms[e.currentTarget.dataset.index], status: '', error: false }); },

  // Installing: the room comes from the form, the lock from its button.
  install() {
    return this.run(async () => {
      const building = this.data.building.trim();
      const room = this.data.room.trim();
      const floor = Number(this.data.floor);
      if (!building || !room || !Number.isInteger(floor) || floor === 0) throw new Error('请填写楼栋、楼层和房间');
      const progress = status => { if (!this.closed) this.setData({ status }); };
      progress('正在找刚按过设置键的门锁');
      const heard = await ble.findPressed();
      const known = {};
      if (heard.length) {
        (await this.api('POST', '/mobile/v1/staff/boards', { locks: heard.slice(0, 32).map(d => d.eui) }))
          .forEach(b => { known[b.lock] = b; });
      }
      const free = heard.filter(d => known[d.eui] && known[d.eui].known && known[d.eui].state === 'registered');
      if (heard.length && !free.length) {
        const b = known[heard[0].eui];
        throw new Error(b && b.known ? '找到的门锁已登记在 ' + b.building + ' ' + b.room + '，请按要安装的那把锁的设置键'
          : '找到的门锁不在平台库存里，请先导入出厂清单');
      }
      const chosen = await field.pick(free, {
        progress, stopped: () => this.closed,
        challenge: lock => this.api('POST', '/mobile/v1/staff/field', { lock }),
        prove: (device, question) => ble.prove(device, question, () => {}),
        confirm: eui => ask('是这把锁响了吗？', building + ' ' + room + ' · 主板尾号 ' + eui.slice(-8) +
          '。目标门锁会响一声并亮绿灯。', '是这把', '不是'),
      });
      if (this.closed) return;
      progress('正在登记房间');
      let done;
      try {
        done = await this.api('POST', '/mobile/v1/staff/install',
          { lock: chosen.eui, proof: chosen.proof, building, floor, room, phone_only: this.data.phoneOnly });
      } catch (error) {
        if (/occupied/.test(error.detail || '')) throw new Error('这个房间已经有门锁，换主板请用“更换主板”');
        throw error;
      }
      wx.setStorageSync(PLACE, { building, floor: this.data.floor });
      this.setData({ room: '' });
      if (done.next) return this.open(Object.assign({ proven: true }, done.next));
      progress(building + ' ' + room + ' 已登记。' + (done.gateway ? '网关正在自动绑定' : '附近网关上线后会自动绑定') + '，可以装下一把');
    });
  },

  // Everything else works on a room that already has a lock.
  start() {
    return this.run(async () => {
      const { action, picked, oldDead, keepPanel } = this.data;
      const reason = this.data.reason.trim();
      if (action === 'panel') {
        if (!(await ask('已换好前面板？', picked.label + ' 原来的指纹和人脸会删除，需要重新录入。门卡和密码不受影响。', '确认', '取消', true))) return;
        const res = await this.api('POST', '/mobile/v1/staff/locks/' + picked.lock + '/panel-replaced');
        this.setData({ picked: null, status: '已登记，' + res.total + ' 条指纹和人脸正在删除，请通知住户重新录入' });
        return;
      }
      const order = { action };
      if (action === 'replace') {
        order.keep_panel = keepPanel;
        if (oldDead) {
          if (!reason) throw new Error('请写明旧主板的故障');
          order.old_dead = true;
          order.reason = reason;
        }
      }
      this.open(await this.api('POST', '/mobile/v1/staff/locks/' + picked.lock + '/work-orders', order));
    });
  },
  open(order) {
    getApp().order = order;
    wx.navigateTo({ url: '/pages/access/access' });
  },
});
