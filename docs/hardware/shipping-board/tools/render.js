// Render SVG files to PNG: node render.js a.svg b.svg ...
const { chromium } = require('playwright');
const path = require('path');
(async () => {
  const b = await chromium.launch();
  const p = await b.newPage({ viewport: { width: 1400, height: 900 }, deviceScaleFactor: 2 });
  for (const f of process.argv.slice(2)) {
    await p.goto('file://' + path.resolve(f));
    await p.screenshot({ path: f.replace(/\.svg$/, '.png') });
  }
  await b.close();
})();
