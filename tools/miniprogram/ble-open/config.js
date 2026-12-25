// Set to the campus HTTPS host. No AppSecret or service tokens on the phone.
// When true, the school's /campus/v1/wechat-ticket exchanges a wx.login
// code for a one-use grant. Otherwise the pilot accepts a backend ticket QR.
module.exports = { origin: '', campusLogin: false };
