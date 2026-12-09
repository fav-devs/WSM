// Generates 8 original WSM logo variants (SVG) and the comparison page. node tools/brand/variants/make.mjs
import fs from "node:fs"; import path from "node:path";
const dir = path.dirname(new URL(import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, "$1"));
const frame = (bg, body, sheen = ".34", edge = ".28") => `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1024 1024">
  <defs>${bg}
    <linearGradient id="sh" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#fff" stop-opacity="${sheen}"/><stop offset=".5" stop-color="#fff" stop-opacity="0"/></linearGradient>
    <filter id="ds" x="-20%" y="-20%" width="140%" height="150%"><feDropShadow dx="0" dy="24" stdDeviation="24" flood-color="#000" flood-opacity=".38"/></filter>
    <linearGradient id="wh" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#fff"/><stop offset="1" stop-color="#DCE6FA"/></linearGradient>
  </defs>
  <rect x="32" y="32" width="960" height="960" rx="224" fill="url(#bg)"/>
  <rect x="32" y="32" width="960" height="480" rx="224" fill="url(#sh)"/>
  ${body}
  <rect x="32.5" y="32.5" width="959" height="959" rx="223.5" fill="none" stroke="#fff" stroke-opacity="${edge}"/>
</svg>
`;
const g = (stops, x2 = "0.3", y2 = "1") => `<linearGradient id="bg" x1="0" y1="0" x2="${x2}" y2="${y2}">${stops.map(([o, c]) => `<stop offset="${o}" stop-color="${c}"/>`).join("")}</linearGradient>`;
const V = {
  "1-glass-window": frame(g([[0, "#5BC0FF"], [1, "#2147D8"]]), `<g filter="url(#ds)"><rect x="212" y="268" width="600" height="488" rx="84" fill="#fff" fill-opacity=".92"/></g>
  <path d="M212 352a84 84 0 0 1 84-84h432a84 84 0 0 1 84 84v20H212z" fill="#2F5DE8" fill-opacity=".2"/><circle cx="290" cy="320" r="20" fill="#2F5DE8" fill-opacity=".6"/><circle cx="348" cy="320" r="20" fill="#2F5DE8" fill-opacity=".4"/><circle cx="406" cy="320" r="20" fill="#2F5DE8" fill-opacity=".25"/>`),
  "2-cascade": frame(g([[0, "#38D3C0"], [1, "#1C4FD1"]]), `<rect x="186" y="186" width="480" height="380" rx="70" fill="#fff" fill-opacity=".26"/><rect x="262" y="270" width="500" height="400" rx="74" fill="#fff" fill-opacity=".5"/>
  <g filter="url(#ds)"><rect x="338" y="360" width="500" height="440" rx="78" fill="url(#wh)"/></g><rect x="338" y="360" width="500" height="92" rx="78" fill="#1C4FD1" fill-opacity=".16"/>`),
  "3-peel": frame(g([[0, "#6A8CFF"], [1, "#1B2FA8"]]), `<g filter="url(#ds)"><path d="M232 330a82 82 0 0 1 82-82h396a82 82 0 0 1 82 82v250L640 780H314a82 82 0 0 1-82-82z" fill="url(#wh)"/></g>
  <path d="M792 580L640 780V662a82 82 0 0 1 82-82z" fill="#9DB4FF"/><path d="M232 330a82 82 0 0 1 82-82h396a82 82 0 0 1 82 82v18H232z" fill="#2F4BE0" fill-opacity=".18"/>`),
  "4-portal-dark": frame(`<linearGradient id="bg" x1="0" y1="0" x2="0" y2="1"><stop offset="0" stop-color="#232C46"/><stop offset="1" stop-color="#0B1020"/></linearGradient><linearGradient id="pg" x1="0" y1="0" x2="1" y2="1"><stop offset="0" stop-color="#6FE3FF"/><stop offset="1" stop-color="#3A6DFF"/></linearGradient>`,
  `<rect x="236" y="276" width="552" height="472" rx="80" fill="none" stroke="url(#pg)" stroke-width="44"/><rect x="236" y="276" width="552" height="130" rx="80" fill="url(#pg)" fill-opacity=".35"/><circle cx="512" cy="560" r="64" fill="url(#pg)"/>`, ".2", ".18"),
  "5-split": frame(g([[0, "#43A6FF"], [1, "#1B3FC9"]]), `<g filter="url(#ds)"><path d="M222 340a84 84 0 0 1 84-84h206v512H306a84 84 0 0 1-84-84z" fill="url(#wh)"/><path d="M512 256h206a84 84 0 0 1 84 84v344a84 84 0 0 1-84 84H512z" fill="#2B3350"/></g>
  <circle cx="300" cy="332" r="18" fill="#2F5DE8" fill-opacity=".5"/><circle cx="352" cy="332" r="18" fill="#2F5DE8" fill-opacity=".3"/><rect x="566" y="318" width="170" height="28" rx="14" fill="#fff" fill-opacity=".5"/>`),
  "6-monogram-frames": frame(g([[0, "#1F2A4A"], [1, "#0C1226"]], "0.2", "1"), `<path d="M232 300L346 724L512 440L678 724L792 300" fill="none" stroke="#5CB8FF" stroke-width="96" stroke-linecap="round" stroke-linejoin="round" transform="translate(-20 -16)" opacity=".9"/><path d="M232 300L346 724L512 440L678 724L792 300" fill="none" stroke="#fff" stroke-width="96" stroke-linecap="round" stroke-linejoin="round" transform="translate(20 16)" opacity=".95"/>`, ".18", ".16"),
  "7-sunrise-dock": frame(g([[0, "#FFB35C"], [.55, "#FF6F7D"], [1, "#6A4BD8"]], "0.2", "1"), `<g filter="url(#ds)"><rect x="212" y="240" width="600" height="440" rx="84" fill="#fff" fill-opacity=".94"/></g><rect x="212" y="240" width="600" height="100" rx="84" fill="#FF6F7D" fill-opacity=".18"/><circle cx="512" cy="800" r="26" fill="#fff"/><circle cx="420" cy="800" r="16" fill="#fff" fill-opacity=".55"/><circle cx="604" cy="800" r="16" fill="#fff" fill-opacity=".55"/>`),
  "8-grid-panes": frame(g([[0, "#3BE0B0"], [1, "#127ACB"]]), `<g filter="url(#ds)"><rect x="236" y="236" width="256" height="256" rx="56" fill="#fff" fill-opacity=".95"/><rect x="532" y="236" width="256" height="256" rx="56" fill="#fff" fill-opacity=".6"/><rect x="236" y="532" width="256" height="256" rx="56" fill="#fff" fill-opacity=".6"/><rect x="532" y="532" width="256" height="256" rx="56" fill="#fff" fill-opacity=".95"/></g>`),
};
for (const [k, v] of Object.entries(V)) fs.writeFileSync(path.join(dir, `${k}.svg`), v);
const names = Object.keys(V);
fs.writeFileSync(path.join(dir, "sheet.html"), `<!doctype html><meta charset=utf-8><style>
body{margin:0;width:1600px;margin:0;font:15px "Segoe UI",sans-serif;background:#f3f4f8;color:#1b1d24}
.grid{display:grid;grid-template-columns:repeat(4,1fr)}
.c{padding:28px 24px 22px;display:grid;justify-items:center;gap:16px;border:1px solid #e1e3ea}
.dark{background:#14161d;color:#eee;border-color:#22252e}
.big{width:260px;height:260px;filter:drop-shadow(0 14px 18px rgba(0,0,0,.3))}
.s{display:flex;gap:14px;align-items:end}b{font-size:17px}
</style><div class=grid id=g></div><script>
const n=${JSON.stringify(names)};
g.innerHTML=n.map((k,i)=>'<div class="c '+(i%2?'dark':'')+'"><b>'+k.replace('-',' ').replace(/-/g,' ')+'</b><img class=big src="'+k+'.svg"><div class=s>'+[16,24,32,48,64].map(s=>'<img src="'+k+'.svg" width='+s+' height='+s+'>').join('')+'</div></div>').join('');
</script>`);
