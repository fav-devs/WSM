// Eight flat WSM glyph variants: square (Windows) meets circle/round (Mac). node tools/brand/flat/make.mjs
import fs from "node:fs"; import path from "node:path";
const dir = path.dirname(new URL(import.meta.url).pathname.replace(/^\/([A-Za-z]:)/, "$1"));
const NAVY = "#0E1A3A", BLUE = "#2F7BFF", MINT = "#4FE3C1", WHITE = "#FFFFFF";
const tile = (bg, body, defs = "") => `<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1024 1024"><defs>${defs}</defs><rect x="32" y="32" width="960" height="960" rx="224" fill="${bg}"/>${body}</svg>\n`;
const W = "M236 292L350 732L512 440L674 732L788 292";
const V = {
  "1-square-meets-circle": tile(NAVY, `<clipPath id="c"><rect x="216" y="300" width="380" height="380" rx="28"/></clipPath>
    <rect x="216" y="300" width="380" height="380" rx="28" fill="${BLUE}"/><circle cx="628" cy="520" r="200" fill="${WHITE}"/><circle cx="628" cy="520" r="200" fill="${MINT}" clip-path="url(#c)"/>`),
  "2-diagonal": tile(BLUE, `<rect x="212" y="212" width="320" height="320" rx="24" fill="${WHITE}"/><circle cx="662" cy="662" r="160" fill="${WHITE}"/>`),
  "3-bite": tile(BLUE, `<path d="M236 236H788V560A228 228 0 0 0 560 788H236Z" fill="${WHITE}"/>`),
  "4-two-outlines": tile(NAVY, `<rect x="204" y="204" width="456" height="456" rx="30" fill="none" stroke="${WHITE}" stroke-width="60"/><circle cx="616" cy="616" r="226" fill="none" stroke="${MINT}" stroke-width="60"/>`),
  "5-two-vs-make-a-w": tile(NAVY, `<path d="M214 296L364 736L514 296" fill="none" stroke="${WHITE}" stroke-width="96" stroke-linecap="round" stroke-linejoin="round"/><path d="M510 296L660 736L810 296" fill="none" stroke="${MINT}" stroke-width="96" stroke-linecap="round" stroke-linejoin="round"/>`),
  "6-window-orb": tile(NAVY, `<rect x="236" y="236" width="552" height="552" rx="44" fill="none" stroke="${WHITE}" stroke-width="64"/><circle cx="512" cy="512" r="116" fill="${MINT}"/>`),
  "7-halves": tile(BLUE, `<rect x="212" y="252" width="270" height="520" rx="20" fill="${WHITE}"/><path d="M542 252H650A200 200 0 0 1 650 772H542Z" fill="${NAVY}"/>`),
  "8-w-in-window": tile(NAVY, `<rect x="196" y="236" width="632" height="552" rx="36" fill="none" stroke="${WHITE}" stroke-width="56"/><path d="M196 392H828" stroke="${WHITE}" stroke-width="56"/><path d="M372 480L440 690L512 560L584 690L652 480" fill="none" stroke="${MINT}" stroke-width="52" stroke-linecap="round" stroke-linejoin="round"/>`),
};
for (const [k, v] of Object.entries(V)) fs.writeFileSync(path.join(dir, `${k}.svg`), v);
const names = Object.keys(V);
fs.writeFileSync(path.join(dir, "sheet.html"), `<!doctype html><meta charset=utf-8><style>
body{margin:0;width:1600px;font:15px "Segoe UI",sans-serif;background:#f3f4f8;color:#1b1d24}
.grid{display:grid;grid-template-columns:repeat(4,1fr)}
.c{padding:28px 24px 22px;display:grid;justify-items:center;gap:16px;border:1px solid #e1e3ea}
.dark{background:#14161d;color:#eee;border-color:#22252e}
.big{width:260px;height:260px}.s{display:flex;gap:14px;align-items:end}b{font-size:17px}
</style><div class=grid id=g></div><script>
const n=${JSON.stringify(names)};
g.innerHTML=n.map((k,i)=>'<div class="c '+((i%2)?'dark':'')+'"><b>'+k.replace('-',' ').replace(/-/g,' ')+'</b><img class=big src="'+k+'.svg"><div class=s>'+[16,24,32,48,64].map(s=>'<img src="'+k+'.svg" width='+s+' height='+s+'>').join('')+'</div></div>').join('');
</script>`);
