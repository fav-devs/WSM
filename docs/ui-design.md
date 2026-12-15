# WSM Manager UI design

The Manager is a native WinUI 3 app and the only Manager WSM has. Its design rules are in
[ui-winui.md](ui-winui.md); the code is in `src/wsm-manager-winui`.

The earlier WebView2/HTML Manager (`src/wsm-manager`: `index.html`, `app.js`, `setup.html`, `setup.js`,
`styles.css`) was removed. Its rules that still apply (status never by colour alone, copy, spacing, motion,
accessibility, the Mac desktop overlay and tray menu specs) moved to `ui-winui.md`; the parts that were specific to
HTML (CSS colour tokens, `<dialog>`, `icons.svg`, `prefers-color-scheme`, the `tools/ui-mock` contrast audit) went
with it. Git history keeps the old document and code. Every feature of the old Manager and where it is in the WinUI
app: [webview-removal-parity.md](webview-removal-parity.md).
