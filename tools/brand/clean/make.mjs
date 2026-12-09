// Clean glyph-on-tile variants in the style of a system-app icon: one subtle blue tile, one white pictogram, one stroke weight.
import fs from "node:fs"; import path from "node:path";
const dir = path.dirname(new URL(import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, "$1"));
const S = 64; // single stroke weight
const tile = (body, a = "#2A7BFF", b = "#1347C2") => `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1024 1024"><defs><linearGradient id="bg" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="${a}"/><stop offset="1" stop-color="${b}"/></linearGradient></defs><rect x="32" y="32" width="960" height="960" rx="224" fill="url(#bg)"/><g fill="none" stroke="#fff" stroke-width="${S}" stroke-linecap="round" stroke-linejoin="round">${body}</g></svg>\n`;
const V = {
  "1-window": tile(`<rect x="226" y="276" width="572" height="472" rx="56"/><path d="M226 408H798"/>`),
  "2-two-panes": tile(`<rect x="226" y="276" width="572" height="472" rx="56"/><path d="M512 276V748"/>`),
  "3-stack": tile(`<rect x="226" y="236" width="440" height="360" rx="48"/><rect x="358" y="428" width="440" height="360" rx="48" fill="#1B5FE0"/>`),
  "4-w-window": tile(`<rect x="226" y="276" width="572" height="472" rx="56"/><path d="M360 440L436 652L512 520L588 652L664 440"/>`),
  "5-square-circle": tile(`<rect x="226" y="262" width="400" height="400" rx="44"/><circle cx="640" cy="640" r="170"/>`),
  "6-launch": tile(`<path d="M600 276H228a0 0 0 0 0 0 0V748H748V424"/><path d="M552 472L798 226M640 226H798V384"/>`),
};
for (const [k, v] of Object.entries(V)) fs.writeFileSync(path.join(dir, `${k}.svg`), v);
const n = Object.keys(V);
fs.writeFileSync(path.join(dir, "sheet.html"), `<!doctype html><meta charset=utf-8><style>body{margin:0;width:1500px;font:15px "Segoe UI",sans-serif;background:#f3f4f8}.g{display:grid;grid-template-columns:repeat(3,1fr)}.c{padding:26px;display:grid;justify-items:center;gap:14px;border:1px solid #e1e3ea}.d{background:#14161d;color:#eee}.big{width:240px;height:240px}.s{display:flex;gap:14px;align-items:end}</style><div class=g id=g></div><script>const n=${JSON.stringify(n)};g.innerHTML=n.map((k,i)=>'<div class="c '+(i%2?'d':'')+'"><b>'+k+'</b><img class=big src="'+k+'.svg"><div class=s>'+[16,24,32,48].map(s=>'<img src="'+k+'.svg" width='+s+' height='+s+'>').join('')+'</div></div>').join('')</script>`);
