// Requests to the school's service. A session comes from a ticket, a staff
// key from the operator; both travel only in the Authorization header.
const { origin } = require('../config');
const configured = /^https:\/\/[a-zA-Z0-9.-]+(:\d+)?$/.test(origin);

const MESSAGES = {
  401: '授权已使用或已失效，请重新领取',
  403: '当前授权无法执行此操作',
  404: '平台没有这块主板，请先导入出厂清单',
  409: '核验未通过或状态已变化，请按一次设置键后重试，仍不行请联系后台',
};

function request(method, path, data, token) {
  return new Promise((resolve, reject) => {
    if (!configured) return reject(new Error('请先配置学校的 HTTPS 服务地址'));
    wx.request({
      url: origin + path, method, data, timeout: 8000,
      header: token ? { Authorization: 'Bearer ' + token } : {},
      success: ({ statusCode, data: body }) => {
        if (statusCode >= 200 && statusCode < 300) return resolve(body);
        const error = new Error(MESSAGES[statusCode] || '服务暂时不可用，请稍后重试');
        error.status = statusCode;
        error.detail = typeof body === 'string' ? body.trim() : '';
        return reject(error);
      },
      fail: () => reject(new Error('未连接学校服务，请检查校园网')),
    });
  });
}

const post = (path, data, session) =>
  request('POST', path === 'login' ? '/campus/v1/wechat-ticket' : '/mobile/v1/' + path, data, session);

module.exports = { configured, request, post };
