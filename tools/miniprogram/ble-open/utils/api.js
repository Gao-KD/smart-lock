// Requests to the school's service. A session comes from a login or a ticket,
// a staff key from the operator; all travel only in the Authorization header.
const { origin } = require('../config');
const configured = /^https:\/\/[a-zA-Z0-9.-]+(:\d+)?$/.test(origin);

const MESSAGES = {
  401: '授权已到期或设备已变更，请核对最新授权',
  403: '当前授权无法执行此操作，请联系管理员',
  404: '平台没有这块主板，请先导入出厂清单',
  409: '核验未通过或状态已变化，请按一次设置键后重试，仍不行请联系管理员',
  429: '请求太频繁，请稍后重试',
  501: '学校还没有开通微信登录，请扫描管理员出示的授权码',
};
// What the same status means at the steps before the door.
const STEPS = {
  '/mobile/v1/login': { 401: '微信授权已失效，请重新登录' },
  '/mobile/v1/exchange': { 401: '授权码已使用或失效，请重新领取' },
  '/mobile/v1/grants': { 401: '登录已失效，请重新登录' },
  '/mobile/v1/select': { 401: '登录已失效，请重新登录', 409: '授权有变化或工单正在处理，请刷新列表后再试' },
};

function request(method, path, data, token) {
  return new Promise((resolve, reject) => {
    if (!configured) return reject(new Error('请先配置学校的 HTTPS 服务地址'));
    wx.request({
      url: origin + path, method, data, timeout: 8000,
      header: token ? { Authorization: 'Bearer ' + token } : {},
      success: ({ statusCode, data: body }) => {
        if (statusCode === 204) return resolve(null);
        if (statusCode >= 200 && statusCode < 300 && body && typeof body === 'object') return resolve(body);
        const step = STEPS[path] || {};
        const error = new Error(step[statusCode] || MESSAGES[statusCode] || '门禁服务暂时不可用，请稍后再试或联系管理员');
        error.status = statusCode;
        error.path = path;
        error.detail = typeof body === 'string' ? body.trim() : '';
        return reject(error);
      },
      fail: () => reject(Object.assign(new Error('无法连接门禁服务，请检查校园网'), { path })),
    });
  });
}

const post = (path, data, session) => request('POST', '/mobile/v1/' + path, data, session);

module.exports = { configured, request, post };
