// Downloads the MSVC compiler + Windows SDK from Microsoft's official Visual Studio
// channel manifest into a portable folder, so no admin rights are needed.
const fs = require('fs'), path = require('path');
const root = path.resolve(process.argv[2] || path.join(__dirname, '..', 'toolchain'));
const dl = path.join(root, '_dl');
fs.mkdirSync(dl, { recursive: true });

const cmpVer = (a, b) => {
  const x = a.split('.').map(Number), y = b.split('.').map(Number);
  for (let i = 0; i < Math.max(x.length, y.length); i++) if ((x[i] || 0) !== (y[i] || 0)) return (x[i] || 0) - (y[i] || 0);
  return 0;
};

async function get(url, file) {
  if (fs.existsSync(file) && fs.statSync(file).size > 0) return;
  for (let attempt = 0; attempt < 3; attempt++) {
    try {
      const r = await fetch(url);
      if (!r.ok) throw new Error(r.status + ' ' + url);
      fs.writeFileSync(file, Buffer.from(await r.arrayBuffer()));
      return;
    } catch (e) { if (attempt === 2) throw e; }
  }
}

async function pool(items, n, fn) {
  let i = 0;
  await Promise.all(Array.from({ length: n }, async () => { while (i < items.length) await fn(items[i++]); }));
}

(async () => {
  const ch = await (await fetch('https://aka.ms/vs/17/release/channel')).json();
  const item = ch.channelItems.find(i => i.id === 'Microsoft.VisualStudio.Manifests.VisualStudio');
  const man = await (await fetch(item.payloads[0].url)).json();
  const pk = {};
  for (const p of man.packages) (pk[p.id.toLowerCase()] ??= []).push(p);
  const pick = id => (pk[id] || []).find(p => !p.language || p.language === 'en-US' || p.language === 'neutral') || (pk[id] || [])[0];

  const suffix = '.tools.hostx64.targetx64.base';
  const vers = Object.keys(pk).filter(k => k.startsWith('microsoft.vc.') && k.endsWith(suffix))
    .map(k => k.slice('microsoft.vc.'.length, -suffix.length)).filter(v => /^[\d.]+$/.test(v)).sort(cmpVer);
  const v = vers.at(-1);
  const sdks = Object.keys(pk).filter(k => /^win11sdk_10\.0\.\d+$/.test(k)).sort((a, b) => cmpVer(a.split('_')[1], b.split('_')[1]));
  const sdkId = sdks.at(-1);
  console.log('MSVC', v, 'SDK', sdkId);

  const vsix = [];
  for (const id of [`microsoft.vc.${v}${suffix}`, `microsoft.vc.${v}.tools.hostx64.targetx64.res.base`,
    `microsoft.vc.${v}.crt.headers.base`, `microsoft.vc.${v}.crt.x64.desktop.base`, `microsoft.vc.${v}.crt.x64.store.base`]) {
    const p = pick(id);
    if (!p) { console.log('missing', id); continue; }
    for (const pl of p.payloads || []) vsix.push({ url: pl.url, file: path.join(dl, id + '.vsix') });
  }

  const sdkPkg = pick(sdkId);
  const deps = Object.keys(sdkPkg.dependencies || {});
  const sdkInner = (sdkPkg.payloads || []).length ? sdkPkg : pick(deps[0].toLowerCase());
  const wanted = [
    'Windows SDK for Windows Store Apps Tools-x86_en-us.msi',
    'Windows SDK for Windows Store Apps Headers-x86_en-us.msi',
    'Windows SDK for Windows Store Apps Headers OnecoreUap-x86_en-us.msi',
    'Windows SDK OnecoreUap Headers x64-x64_en-us.msi',
    'Windows SDK OnecoreUap Headers x86-x86_en-us.msi',
    'Windows SDK for Windows Store Apps Libs-x86_en-us.msi',
    'Universal CRT Headers Libraries and Sources-x86_en-us.msi',
    'Windows SDK Desktop Headers x64-x86_en-us.msi',
    'Windows SDK Desktop Headers x86-x86_en-us.msi',
    'Windows SDK Desktop Libs x64-x86_en-us.msi',
  ];
  const byName = {};
  for (const pl of sdkInner.payloads) byName[pl.fileName.split(/[\\/]/).pop().toLowerCase()] = pl;
  const msis = wanted.map(w => byName[w.toLowerCase()]).filter(Boolean);
  const msiFiles = msis.map(m => ({ url: m.url, file: path.join(dl, m.fileName.split(/[\\/]/).pop()) }));

  await pool([...vsix, ...msiFiles], 8, async d => { await get(d.url, d.file); console.log('got', path.basename(d.file)); });

  const cabs = new Set();
  for (const m of msiFiles) for (const c of fs.readFileSync(m.file).toString('latin1').match(/[0-9a-f]{32}\.cab/g) || []) cabs.add(c);
  const cabDl = [...cabs].map(c => byName[c]).filter(Boolean).map(pl => ({ url: pl.url, file: path.join(dl, pl.fileName.split(/[\\/]/).pop()) }));
  console.log('cabs', cabDl.length);
  await pool(cabDl, 8, async d => { await get(d.url, d.file); });

  fs.writeFileSync(path.join(dl, 'list.json'), JSON.stringify({ msvc: v, sdk: sdkId, vsix: vsix.map(x => x.file), msi: msiFiles.map(x => x.file) }, null, 1));
  console.log('done');
})().catch(e => { console.error(e); process.exit(1); });

