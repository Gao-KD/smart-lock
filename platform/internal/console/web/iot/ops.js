const $ = id => document.getElementById(id);
const roleNames = {student: '学生', teacher: '老师', warden: '宿管', user: '普通用户', technician: '维修人员'};
const actionNames = {open: '手机开门', status: '查询状态', inspect: '现场检查', activate: '激活门锁',
  sync: '补发凭证', replace: '更换主板', unbind: '解除门锁绑定'};
const grantStates = {active: '有效', expired: '已过期', revoked: '已撤销', changed: '设备已变更', completed: '已完成', submitted: '已提交，待核对'};
const deviceStates = {registered: '待安装', held: '已预留', installed: '已安装', assigned: '已分配', binding: '绑定中', bound: '已激活'};
const views = {
  fleet: ['设备台账', '按楼栋查看门锁和网关，管理安装位置与接入方式。', '楼栋、房号、设备 EUI、网关或批次'],
  access: ['门禁授权', '按人员和房间授权。用户在小程序绑定微信后，即可领取有效权限。', '用户 ID、房号或门锁 EUI'],
  jobs: ['维修工单', '具名工单有效期为 10 分钟，维修人员到场后在小程序完成蓝牙核验。', '维修人员 ID、房号或门锁 EUI'],
  accounts: ['微信绑定', '核对人员身份后，将小程序中的绑定码关联至学校用户 ID。', '学校用户 ID']
};
const dateFmt = new Intl.DateTimeFormat('zh-CN', {dateStyle: 'medium', timeStyle: 'short', hour12: false});
const when = time => dateFmt.format(new Date(time));
const place = d => !d.building ? '未安装' : [d.building, d.floor && d.floor + ' 层', d.room || (d.position && '位置 ' + d.position)].filter(Boolean).join(' · ');
const isLock = d => d.kind === 'lock';
const held = d => Date.parse(d.held_until) > Date.now();
const stateOf = d => held(d) ? 'held' : d.state;
const owner = g => g.role === 'technician' ? 'jobs' : 'access';
const modal = $('modal');
let fleet = [], grants = [], bindings = [], wechatEnabled, view = 'fleet';
let token = '', session, page, headers, filtered;

// All API strings, including factory notes, are text. No HTML interpolation.
function el(tag, className, ...children) {
  const node = document.createElement(tag);
  if (className) node.className = className;
  node.append(...children.filter(c => c !== undefined && c !== null));
  return node;
}
function icon(id) {
  const ns = 'http://www.w3.org/2000/svg';
  const svg = document.createElementNS(ns, 'svg');
  const use = document.createElementNS(ns, 'use');
  use.setAttribute('href', '#' + id);
  svg.setAttribute('aria-hidden', 'true');
  svg.append(use);
  return svg;
}
function button(text, onClick, className, glyph) {
  const b = el('button', className, glyph && icon(glyph), text);
  b.type = 'button';
  b.onclick = onClick;
  return b;
}
const hint = (msg, type = 'info') => el('p', type, msg);
const code = text => el('code', '', text);
const field = (label, control) => el('label', '', label, control);
const row = (...items) => el('div', 'row', ...items);
const stack = (...items) => el('div', 'stack', ...items);
const input = (type, attrs) => Object.assign(el('input'), {type, required: true}, attrs);
function select(entries, value) {
  const control = el('select');
  control.required = true;
  for (const [id, label] of entries) control.add(new Option(label, id));
  if (value !== undefined) control.value = value;
  return control;
}
function notice(msg, type = 'success') {
  $('notice').className = type;
  $('notice').replaceChildren();
  if (msg) $('notice').append(msg, button('关闭', () => notice('')));
}

async function api(path, method = 'GET', body) {
  const headers = {Authorization: 'Bearer ' + token};
  if (body && !(body instanceof FormData)) {
    headers['Content-Type'] = 'application/json';
    body = JSON.stringify(body);
  }
  let res;
  try {
    res = await fetch(path, {method, headers, body, mode: 'same-origin', credentials: 'omit',
      cache: 'no-store', redirect: 'error', signal: session.signal});
  } catch {
    throw Error(method === 'GET' ? '连接失败，请检查平台服务。' : '连接中断，操作结果未知。请刷新台账核对后再操作。');
  }
  if (res.status === 401) {
    signOut();
    $('login-error').textContent = '运维令牌无效，请重新登录。';
    throw Error('未登录');
  }
  if (!res.ok) {
    const msg = (await res.text()).trim().slice(0, 240);
    throw Error('操作失败（' + res.status + '） ' + msg);
  }
  return res.status === 204 ? null : res.json();
}
function signOut() {
  session?.abort();
  token = '';
  fleet = []; grants = []; bindings = [];
  filtered = []; view = 'fleet';
  $('secret').value = '';
  $('login-error').textContent = '';
  $('workspace').hidden = true;
  $('login').hidden = false;
  modal.close();
  clearDialog();
  for (const id of ['actions','filters','rows','stats','pager','notice']) $(id).replaceChildren();
}
async function refresh(reset = false) {
  const current = session;
  $('reload').disabled = true;
  try {
    const [devices, permissions, people] = await Promise.all([
      api('/api/fleet'), api('/iot/v1/grants'), api('/iot/v1/bindings')
    ]);
    if (current !== session || current.signal.aborted) return;
    fleet = devices || [];
    grants = permissions.grants || [];
    bindings = people.bindings || [];
    wechatEnabled = people.wechat_enabled;
    $('asof').textContent = new Date().toLocaleTimeString('zh-CN', {hour12: false}) + ' 更新';
    $('login').hidden = true;
    $('workspace').hidden = false;
    render(reset);
  } finally {
    if (session === current) $('reload').disabled = false;
  }
}
$('access').onsubmit = async e => {
  e.preventDefault();
  const submit = $('access').querySelector('button');
  submit.disabled = true;
  $('login-error').textContent = '';
  session = new AbortController();
  token = $('secret').value.trim();
  $('secret').value = '';
  try { await refresh(true); }
  catch (err) {
    if (token) { signOut(); $('login-error').textContent = err.message; }
  } finally { submit.disabled = false; }
};
$('logout').onclick = signOut;
window.addEventListener('pagehide', signOut);
$('reload').onclick = () => {
  notice('');
  refresh().catch(err => { if (token) notice('刷新失败，当前为上次数据。' + err.message, 'error'); });
};
const tabs = document.querySelectorAll('nav button');
for (const tab of tabs) tab.onclick = () => {
  view = tab.dataset.view;
  notice('');
  render(true);
};

function render(reset) {
  const [title, subtitle, placeholder] = views[view];
  for (const tab of tabs) {
    if (tab.dataset.view === view) tab.setAttribute('aria-current', 'page');
    else tab.removeAttribute('aria-current');
  }
  $('title').textContent = title;
  $('subtitle').textContent = subtitle;
  const list = view === 'fleet' ? fleet : view === 'accounts' ? bindings : grants.filter(g => owner(g) === view);
  const actions = $('actions'), filters = $('filters'), stats = $('stats');
  const previous = {};
  if (!reset) for (const f of filters.querySelectorAll('input,select')) previous[f.name] = f.value;
  filters.replaceChildren(); actions.replaceChildren(); stats.replaceChildren();
  const search = input('search', {placeholder, name: 'query', value: previous.query || '', required: false});
  search.setAttribute('aria-label', placeholder);
  const conditions = [];
  const filter = (label, options, valueOf) => {
    const control = select([['', label], ...options]);
    control.name = label;
    control.required = false;
    control.setAttribute('aria-label', label);
    control.value = previous[label] || '';
    if (control.selectedIndex < 0) control.selectedIndex = 0;
    control.onchange = apply;
    conditions.push(item => !control.value || valueOf(item) === control.value);
    filters.append(control);
  };
  const stat = (label, test, glyph) => stats.append(el('div', 'stat', icon(glyph), label, el('strong', '', list.filter(test).length)));
  filters.append(el('div', 'search', icon('search'), search));
  search.oninput = apply;
  const add = (label, f) => actions.append(button(label, f, 'primary', 'plus'));
  let searchKeys;
  if (view === 'fleet') {
    headers = ['设备 / EUI', '安装位置', '接入方式', '安装状态', '操作'];
    actions.append(button('导入出厂文件', importDevices, '', 'upload'));
    add('登记安装', () => install());
    stat('门锁总数', isLock, 'door');
    stat('已激活门锁', d => d.state === 'bound', 'check');
    stat('待激活门锁', d => isLock(d) && d.building && d.state !== 'bound', 'list');
    stat('网关总数', d => !isLock(d), 'radio');
    filter('全部楼栋', [...new Set(fleet.map(d => d.building).filter(Boolean))].map(b => [b,b]), d => d.building);
    filter('全部设备', [['lock','门锁'],['gateway','网关']], d => d.kind);
    filter('全部状态', Object.entries(deviceStates), stateOf);
    searchKeys = d => [d.eui, place(d), d.id, d.primary, d.backup, d.model, d.batch, d.note];
  } else if (view === 'accounts') {
    headers = ['学校用户 ID', '绑定时间', '操作'];
    if (wechatEnabled) add('绑定微信', bindUser);
    else $('subtitle').textContent = '平台尚未启用微信登录，暂不可新增绑定。';
    searchKeys = b => [b.user_id];
  } else {
    const jobs = view === 'jobs';
    headers = ['学校用户 ID', '角色', '房间 / 门锁', '权限', '到期时间', '状态', '操作'];
    if (jobs && wechatEnabled === false) actions.append(button('联调票据', () => grantForm(true, null, true)));
    add(jobs ? '新建工单' : '新增授权', () => grantForm(jobs));
    filter('全部角色', Object.entries(roleNames).filter(([role]) => jobs === (role === 'technician')), g => g.role);
    filter('全部操作', Object.entries(actionNames).filter(([act]) => jobs !== ['open','status'].includes(act)), g => g.action);
    filter('全部状态', Object.entries(grantStates), g => g.state);
    searchKeys = g => [g.user_id, g.room, g.lock, ...(g.spares || [])];
  }
  filters.append(button('重置', () => render(true)));
  $('head').replaceChildren(el('tr', '', ...headers.map(h => el('th', '', h))));
  function apply() {
    const key = search.value.trim().toLowerCase();
    filtered = list.filter(item => conditions.every(fn => fn(item)) &&
      (!key || searchKeys(item).join(' ').toLowerCase().includes(key)));
    paginate(1);
  }
  apply();
}

function cellRow(item) {
  const links = el('div', 'links');
  const link = (text, f, style) => links.append(button(text, f, style));
  const tag = (text, style) => el('span', 'tag ' + style, text);
  const small = text => el('small', '', text);
  const cells = [];
  if (view === 'fleet') {
    const d = item, state = stateOf(d);
    const name = isLock(d) ? '门锁' : '网关 ' + d.id;
    const mode = !isLock(d) ? '—' : d.phone_only ? '仅手机' : d.primary || (d.building ? '待分配网关' : '—');
    cells.push([name, small(code(d.eui))], [place(d), small(d.note || '')],
      [mode, small(d.backup ? '备用 ' + d.backup : '')],
      [tag(deviceStates[state], ['held','assigned','binding'].includes(state) ? 'pending' : state === 'bound' || (!isLock(d) && d.building) ? 'ok' : '')]);
    if (state === 'registered') link('安装', () => install(d));
    if (isLock(d) && d.building) {
      if (state === 'bound') link('授权', () => grantForm(false, d));
      link('工单', () => grantForm(true, d));
      if (!d.phone_only && !d.awaiting_tech && state !== 'binding') link('分配网关', () => assign(d));
    }
  } else if (view === 'accounts') {
    cells.push([code(item.user_id)], [when(item.bound_at)]);
    link('解除绑定', () => revoke(item, true), 'remove');
  } else {
    const g = item;
    cells.push([code(g.user_id)], [roleNames[g.role]], [g.room, small(code(g.lock))],
      [actionNames[g.action], small(g.count ? g.count + ' 条凭证' : g.spares ? g.spares.length + ' 块备板' : '')],
      [when(g.valid_to)], [tag(grantStates[g.state], g.state === 'active' ? 'ok' : '')]);
    if (g.state === 'active') link('撤销', () => revoke(g, false), 'remove');
  }
  cells.push([links.childNodes.length ? links : '—']);
  return el('tr', '', ...cells.map((value, i) => {
    const td = el('td', '', ...value);
    td.dataset.label = headers[i];
    return td;
  }));
}
function paginate(n) {
  const size = 20;
  const total = Math.max(1, Math.ceil(filtered.length / size));
  page = Math.min(n, total);
  $('rows').replaceChildren(...filtered.slice((page-1)*size, page*size).map(cellRow));
  if (!filtered.length) {
    const td = el('td','empty',icon('list'),'暂无匹配记录');
    td.colSpan = headers.length;
    $('rows').append(el('tr', '', td));
  }
  const prev = button('上一页', () => paginate(page - 1));
  const next = button('下一页', () => paginate(page + 1));
  prev.disabled = page <= 1; next.disabled = page === total;
  $('pager').replaceChildren(el('span', '', '共 ' + filtered.length + ' 条'), prev, page + ' / ' + total, next);
}

let writing = false, ticketTimer;
function clearDialog() {
  clearTimeout(ticketTimer);
  $('editor').onsubmit = null;
  $('fields').replaceChildren();
  $('form-error').textContent = '';
}
function closeDialog() {
  if (writing) return;
  modal.close();
  clearDialog();
}
$('close').onclick = $('cancel').onclick = closeDialog;
modal.oncancel = e => { e.preventDefault(); closeDialog(); };

function present(title, content, label, save, danger = false) {
  clearDialog();
  $('dialog-title').textContent = title;
  $('fields').append(...content);
  $('submit').hidden = !save;
  $('submit').textContent = label || '';
  $('submit').className = danger ? 'danger' : 'primary';
  $('cancel').textContent = save ? '取消' : '关闭';
  $('editor').onsubmit = async e => {
    e.preventDefault();
    if (!save || writing || $('reload').disabled) return;
    writing = true;
    $('submit').disabled = true;
    $('fields').inert = true;
    $('form-error').textContent = '';
    try {
      const result = await save();
      if (!token) return;
      if (result.show) result.show();
      else { modal.close(); clearDialog(); }
      if (result.message) notice(result.message);
      if (!result.skipRefresh) {
        try { await refresh(); }
        catch (err) { if (token) notice('操作已提交，刷新失败，请重新加载台账。' + err.message, 'warning'); }
      }
    } catch (err) {
      if (token) $('form-error').textContent = err.message;
    } finally {
      $('fields').inert = false;
      writing = false;
      $('submit').disabled = false;
    }
  };
  if (!modal.open) modal.showModal();
  modal.scrollTop = 0;
}
function requiredValue(control) {
  const value = control.value.trim();
  if (!value) throw Error('请填写完整，内容不能全为空格。');
  return value;
}
function userInput() {
  return input('text', {inputMode: 'numeric', pattern: '[1-9][0-9]{0,9}', maxLength: 10, placeholder: '学校分配的数字 ID'});
}
function userID(control) {
  const n = Number(control.value);
  if (n > 4294967295 || n < 1 || !Number.isInteger(n)) throw Error('用户 ID 应为 1 至 4294967295 的整数。');
  return n;
}
function expiry(control) {
  const time = new Date(control.value);
  if (!(time > Date.now() && time.getTime() <= 4294967295000)) throw Error('请选择将来的截止时间，最晚至 2106 年 2 月 7 日 06:28:15 UTC。');
  return time.toISOString();
}
function verify(text) {
  const check = input('checkbox');
  return el('label', 'check', check, text);
}

function importDevices() {
  const file = input('file', {accept: '.csv,text/csv'});
  present('导入出厂文件', [hint('请使用出厂工具生成的加密 CSV。平台将跳过已存在的相同设备，逐行报告异常。'),
    field('设备清单', file)], '开始导入', async () => {
      const form = new FormData();
      form.append('file', file.files[0]);
      const report = await api('/api/fleet/import', 'POST', form);
      const errors = report.errors || [];
      const msg = '新增 ' + report.added + ' 台，跳过 ' + report.skipped + ' 台，异常 ' + errors.length + ' 条。';
      return {show: () => present('导入结果', [
        hint(msg, errors.length ? 'warning' : 'success'), el('div', 'box', ...errors.map(m => el('p','', m)))
      ])};
    });
}
function install(device) {
  const available = fleet.filter(d => stateOf(d) === 'registered');
  if (!available.length) return present('登记安装', [hint('暂无可安装设备，请先导入出厂文件。')]);
  const selected = select([['','请选择设备'], ...available.map(d => [d.eui, (isLock(d) ? '门锁 ' : '网关 ') + d.eui + '  ' + (d.id || d.model || '')])], device?.eui);
  const building = input('text', {placeholder: '楼栋名称'});
  const floor = input('number', {placeholder: '不可为 0'});
  const room = input('text', {placeholder: '按门牌填写'});
  const mode = select([['','请选择接入方式'],['gateway','有网关'],['phone','仅手机']]);
  const position = input('number',{min: 1, placeholder: '从 1 开始'});
  const note = input('text', {required: false, placeholder: '例如东侧走廊'});
  const extra = stack();
  const current = () => available.find(d => d.eui === selected.value);
  selected.onchange = () => {
    const d = current();
    extra.replaceChildren();
    if (!d) return;
    if (isLock(d)) extra.append(row(field('房号', room), field('接入方式', mode)),
      hint('仅手机模式需维修人员现场激活。未激活的门锁仍处于出厂体验状态，请勿交付。', 'warning'));
    else extra.append(field('走廊位置序号', position), field('位置备注（选填）', note));
  };
  selected.onchange();
  present('登记安装', [field('待安装设备', selected), row(field('楼栋', building), field('楼层', floor)), extra],
    '确认安装', async () => {
      const d = current();
      const body = {code: d.eui, building: requiredValue(building), floor: Number(floor.value)};
      if (!body.floor) throw Error('楼层不能为 0。');
      if (isLock(d)) {
        body.room = requiredValue(room);
        if (fleet.some(x => isLock(x) && x.building === body.building && x.room === body.room))
          throw Error('该房间已有门锁。请核对房号，换板请走维修工单。');
        body.phone_only = mode.value === 'phone';
      } else Object.assign(body, {position: Number(position.value), note: note.value.trim()});
      const saved = await api('/api/fleet/install', 'POST', body);
      return {message: place(saved) + ' 已登记安装。' + (isLock(saved) ? '请在激活后交付。' : '')};
    });
}
function assign(d) {
  const options = fleet.filter(g => !isLock(g) && g.building === d.building && g.state === 'installed').map(g => [g.id, g.id + ' · ' + place(g)]);
  if (!options.length) return present('分配网关', [hint('请先在同一楼栋登记安装网关。')]);
  const primary = select([['','请选择主网关'], ...options], d.primary);
  const backup = select([['','无备用网关'], ...options], d.backup);
  backup.required = false;
  const mode = select([['manual','手动分配'],['auto','自动分配']]);
  const choices = stack();
  mode.onchange = () => choices.replaceChildren(...(mode.value === 'manual' ? [field('主网关',primary),field('备用网关',backup)] : []));
  mode.onchange();
  const bound = d.state === 'bound';
  present('分配网关', [hint(place(d) + ' · ' + d.eui),
    bound ? hint('更改后门锁将重新绑定，可能影响已发放的授权。', 'warning') : field('分配方式',mode),
    choices, verify('已核对门锁和网关所在位置')], '确认分配', async () => {
      const body = {lock: d.eui, auto: mode.value === 'auto'};
      if (!body.auto) {
        if (primary.value === backup.value) throw Error('主、备用网关不能相同。');
        if (bound && primary.value === d.primary && backup.value === (d.backup || '')) throw Error('分配未变更。');
        Object.assign(body, {primary: primary.value, backup: backup.value});
      }
      await api('/api/fleet/assign', 'POST', body);
      return {message: '网关分配已提交，请刷新确认门锁绑定状态。'};
    });
}

function bindUser() {
  const uid = userInput();
  const bindingCode = input('text', {maxLength: 12, pattern: '[a-zA-Z0-9]{12}', spellcheck: false, placeholder: '12 位字母或数字'});
  present('绑定微信', [hint('请先通过学校身份系统核验本人，再由本人打开小程序出示绑定码。', 'warning'),
    field('学校用户 ID', uid), field('小程序绑定码', bindingCode), verify('已核对本人身份和学校用户 ID')],
    '确认绑定', async () => {
      const user_id = userID(uid);
      await api('/iot/v1/bindings', 'POST', {user_id, binding_code: bindingCode.value});
      return {message: '用户 ' + user_id + ' 已绑定微信。'};
    });
}
function revoke(item, account) {
  const id = String(item.user_id);
  const title = account ? '解除微信绑定' : '撤销' + (owner(item) === 'jobs' ? '工单' : '授权');
  const details = account ? '用户 ' + id + ' 将无法通过当前微信领取权限。' :
    [item.room, item.lock, roleNames[item.role], actionNames[item.action], '用户 ' + id].join(' · ');
  const check = input('text', {placeholder: '再次输入用户 ID 确认', inputMode: 'numeric'});
  present(title, [hint(details), hint('已签发的离线钥匙在有效期内仍可能可用。', 'warning'),
    field('用户 ID', check)], '确认' + title, async () => {
      if (check.value !== id) throw Error('用户 ID 不一致。');
      await api(account ? '/iot/v1/bindings/' + id : '/iot/v1/grants/' + encodeURIComponent(item.id), 'DELETE');
      return {message: title + '成功。'};
    }, true);
}

function serviceActions(d) {
  const allowed = ['inspect'];
  if (!d) return [];
  if ((d.phone_only && d.state === 'installed') || (!d.phone_only && d.primary && d.state === 'assigned')) allowed.push('activate');
  if (d.state === 'bound') {
    allowed.push('replace', 'unbind');
    if (d.primary && !d.phone_only) allowed.push('sync');
  }
  return allowed;
}
function grantForm(tech, device, lab = false) {
  const title = lab ? '签发联调票据' : tech ? '新建维修工单' : '新增门禁授权';
  const choices = fleet.filter(d => isLock(d) && d.building && (tech || d.state === 'bound'));
  if (!choices.length) return present(title, [hint(tech ? '请先在台账登记安装门锁。' : '暂无已激活的门锁。')]);
  const lock = select([['','请选择目标门锁'], ...choices.map(d => [d.eui, place(d) + ' · ' + d.eui])], device?.eui);
  const current = () => choices.find(d => d.eui === lock.value);
  const uid = userInput();
  const account = el('small');
  if (!lab) uid.oninput = () => {
    account.textContent = !uid.value ? '' : bindings.some(b => b.user_id === Number(uid.value))
      ? '该用户已绑定微信。' : '该用户尚未绑定微信，绑定后才能在小程序领取权限。';
  };
  const role = select(Object.entries(roleNames).filter(([r]) => tech === (r === 'technician')));
  const until = input('datetime-local');
  const extra = stack();
  const details = stack();
  let action, getDetails;
  function configure() {
    const d = current();
    const names = tech ? serviceActions(d) : role.value === 'warden' ? ['open','status'] : ['open'];
    action = select([['','请选择操作'], ...names.map(x => [x, actionNames[x]])]);
    if (names.length === 1) action.value = names[0];
    action.onchange = () => {
      details.replaceChildren();
      getDetails = () => ({});
      const danger = ['replace','unbind'].includes(action.value);
      $('submit').className = danger ? 'danger' : 'primary';
      $('submit').textContent = danger ? '确认签发 · ' + actionNames[action.value] : title;
      if (action.value === 'sync') getDetails = credentialFields(details);
      if (danger) {
        if (action.value === 'replace') getDetails = spareFields(details);
        const confirm = input('text', {maxLength: 6, placeholder: d.eui.slice(-6)});
        const chosen = getDetails;
        details.append(hint('现场清除会删除旧板凭证和日志，恢复任意卡可开的出厂体验模式。请先备份记录并隔离旧板。换板后须重新授权。', 'error'),
          field('输入旧板 EUI 末 6 位以确认', confirm));
        getDetails = () => {
          if (confirm.value.toLowerCase() !== d.eui.slice(-6).toLowerCase()) throw Error('旧板编号不匹配。');
          return chosen();
        };
      }
    };
    extra.replaceChildren(field('允许操作', action), details);
    action.onchange();
  }
  lock.onchange = role.onchange = configure;
  const content = [
    lab ? hint('联调票据仅限封闭测试。持票人可直接兑换一次，记录不会列入具名工单。', 'warning') :
      tech ? hint('仅限指定维修人员使用，有效期 10 分钟。维修前请核对房间与设备。') : hint('仅授权指定房间。每位用户可按需添加多条授权。'),
    field(tech ? '维修人员 ID' : '学校用户 ID', uid), account,
    field('房间与门锁', lock)
  ];
  if (!tech) content.push(row(field('角色', role), field('截止时间（本地）', until)));
  content.push(extra, verify('已核对人员、目标门锁和操作权限'));
  present(title, content, title, async () => {
    const body = {user_id: userID(uid), role: role.value, action: action.value, ...getDetails()};
    if (!tech) body.valid_to = expiry(until);
    if (lab) {
      const result = await api('/iot/v1/locks/' + lock.value + '/work-orders', 'POST', body);
      return {skipRefresh: true, show: () => showTicket(result)};
    }
    const saved = await api('/iot/v1/grants', 'POST', {...body, lock: lock.value});
    return {message: '用户 ' + body.user_id + ' · ' + saved.room + ' · ' + actionNames[body.action] + ' 已签发，有效至 ' + when(saved.valid_to) + '。'};
  });
  configure();
}

function spareFields(parent) {
  const spares = fleet.filter(d => isLock(d) && stateOf(d) === 'registered');
  const checks = spares.map(d => input('checkbox', {required: false, value: d.eui}));
  parent.append(hint('勾选本次可用备板（1 至 16 块）。现场需依次核验新板和旧板。'),
    checks.length ? el('div', 'box', ...checks.map((check, i) =>
      el('label', 'check', check, code(check.value), spares[i].model || ''))) : hint('请先导入可用备板。','warning'));
  return () => {
    const ids = checks.filter(c => c.checked).map(c => c.value);
    if (!ids.length || ids.length > 16) throw Error('请选择 1 至 16 块备板。');
    return {spares: ids};
  };
}
function credentialFields(parent) {
  const rows = stack();
  const items = new Map();
  const add = button('增加凭证', addCredential, '', 'plus');
  parent.append(hint('补发 1 至 8 条凭证。生物凭证仅填写锁内已有模板索引。现场提交后还需核对网关执行结果。'), rows, add);
  function addCredential() {
    const uid = userInput();
    const kind = select([['card','卡片'],['fingerprint','指纹'],['face','人脸']]);
    const until = input('datetime-local');
    const value = stack();
    let identifier;
    kind.onchange = () => {
      const card = kind.value === 'card';
      identifier = card ? input('text', {placeholder: '4、7 或 10 字节十六进制'}) : input('number',{min: 0, max: 65535});
      value.replaceChildren(field(card ? '卡片 UID' : '模板索引', identifier));
    };
    kind.onchange();
    const item = stack(row(field('持有人 ID', uid), field('凭证类型', kind)), value, field('凭证截止时间（本地）', until),
      button('移除这条凭证', () => { items.delete(item); item.remove(); add.disabled = false; }));
    item.classList.add('credential');
    rows.append(item);
    items.set(item, () => {
      const data = {action: 'grant', user_id: userID(uid), kind: kind.value, valid_to: expiry(until)};
      if (kind.value === 'card') {
        data.uid = identifier.value.replace(/[: ]/g, '').toLowerCase();
        if (!/^[0-9a-f]+$/.test(data.uid) || ![8,14,20].includes(data.uid.length)) throw Error('请核对卡片 UID 长度和格式。');
      } else data.index = Number(identifier.value);
      return data;
    });
    add.disabled = items.size >= 8;
  }
  addCredential();
  return () => {
    if (!items.size) throw Error('请添加至少一条凭证。');
    const grants = [...items.values()].map(read => read());
    if (new Set(grants.map(g => g.kind + (g.uid || g.index))).size !== grants.length) throw Error('凭证重复。');
    return {grants};
  };
}
function showTicket(result) {
  const ticket = el('code', 'ticket', result.ticket);
  present('一次性联调票据', [hint('仅本次显示，请当面交给指定维修人员，关闭后清除。', 'warning'),
    ticket, el('p', '', '请在 ' + new Date(result.redeem_by).toLocaleTimeString('zh-CN', {hour12:false}) + ' 前兑换。')]);
  ticketTimer = setTimeout(() => { ticket.textContent = '已过兑换时间'; }, Date.parse(result.redeem_by) - Date.now());
}
