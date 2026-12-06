// SPDX-License-Identifier: AGPL-3.0-or-later
// Chromium against t48-web's HTTPS (chromium-https.sh): what it negotiated and whether it took the
// certificate. node chromium-https.js URL; CHROMIUM names the browser, HOME holds its NSS database.
const {chromium} = require('playwright');
(async () => {
  const b = await chromium.launch({executablePath: process.env.CHROMIUM || undefined});
  const ctx = await b.newContext();
  const page = await ctx.newPage();
  const cdp = await ctx.newCDPSession(page);
  await cdp.send('Network.enable');
  let sec = null;
  cdp.on('Network.responseReceived', e => { if (e.type === 'Document') sec = e.response.securityDetails || sec; });
  let ok = false;
  try {
    const r = await page.goto(process.argv[2]);
    console.log('chromium ' + b.version() + ': ' + r.status() + ' ' + page.url());
    if (sec) console.log('  ' + sec.protocol + ', ' + sec.keyExchangeGroup + ', server signature 0x' +
                         sec.serverSignatureAlgorithm.toString(16) + ', issuer ' + sec.issuer + ', names ' + sec.sanList.join(' '));
    ok = r.status() === 200 && sec && sec.keyExchangeGroup === 'X25519MLKEM768' && sec.serverSignatureAlgorithm === 0x905;
  } catch (e) { console.log('chromium ' + b.version() + ': ' + e.message.split('\n')[0]); }
  await b.close();
  process.exit(ok ? 0 : 1);
})();
