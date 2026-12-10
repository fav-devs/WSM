// "Open with WSM" for wsmlaunch.exe (docs/app-library.md): before installing a .dmg/.pkg/.zip/.tar, show what it holds.
// Included by wsm_app_launcher.cpp after its get/post/utf8/widen/install helpers. A file seen before (same SHA-256)
// answers at once from wsmd's cache; a new one is looked into in macOS (mounted read-only, nothing installed).
// When wsmd is older than the library, or the look inside fails, the install still goes ahead the old way (after asking).

namespace launcher_confirm {

namespace mj = wsm::runtime::mj;

struct Wait { std::string path, result; };

HRESULT CALLBACK wait_cb(HWND h, UINT msg, WPARAM, LPARAM, LONG_PTR ref) {
    auto* w = reinterpret_cast<Wait*>(ref);
    if (msg == TDN_CREATED) {
        SendMessageW(h, TDM_SET_PROGRESS_BAR_MARQUEE, TRUE, 0);
    } else if (msg == TDN_TIMER) {
        const std::string st = get(w->path);
        mj::Value v;
        if (st.empty() || !mj::parse(st, v) || !v.is_obj()) return S_OK;
        const std::wstring stage = widen(v.str("stage"));
        if (!stage.empty()) SendMessageW(h, TDM_SET_ELEMENT_TEXT, TDE_CONTENT, reinterpret_cast<LPARAM>(stage.c_str()));
        if (v.boolean("done", false)) { w->result = st; SendMessageW(h, TDM_CLICK_BUTTON, IDOK, 0); }
    }
    return S_OK;
}

using TdiFn = HRESULT(WINAPI*)(const TASKDIALOGCONFIG*, int*, int*, BOOL*);
TdiFn task_dialog() {
    HMODULE cc = LoadLibraryW(L"comctl32.dll");
    return cc ? reinterpret_cast<TdiFn>(GetProcAddress(cc, "TaskDialogIndirect")) : nullptr;
}

bool ask(const std::wstring& text) {
    return MessageBoxW(nullptr, text.c_str(), L"WSM", MB_YESNO | MB_ICONQUESTION | MB_SETFOREGROUND) == IDYES;
}

}  // namespace launcher_confirm

int open_with_wsm(const std::wstring& file) {
    using namespace launcher_confirm;
    std::error_code ec;
    const std::wstring name = std::filesystem::path(file).filename().wstring();
    if (std::filesystem::is_directory(file, ec)) return install(file);   // an .app folder is one app: nothing to look inside
    auto tdi = task_dialog();
    if (!tdi) return install(file);

    std::string r = post("/api/library/inspect", "{\"path\":" + mj::quote(utf8(file)) + "}");
    mj::Value v;
    if (r.empty() || !mj::parse(r, v) || !v.is_obj() || v.str("error") == "not_found") return install(file);   // an older wsmd
    if (v.boolean("ok", false) && !v.boolean("done", false)) {
        Wait w;
        w.path = "/api/library/inspect/job?id=" + std::to_string(static_cast<long long>(v.num("job", 0)));
        TASKDIALOGCONFIG c{};
        c.cbSize = sizeof(c);
        c.dwFlags = TDF_SHOW_MARQUEE_PROGRESS_BAR | TDF_CALLBACK_TIMER | TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
        c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
        c.pszWindowTitle = L"WSM";
        const std::wstring head = L"Looking inside " + name;
        c.pszMainInstruction = head.c_str();
        c.pszContent = L"Getting ready";
        c.pszFooter = L"Nothing is installed yet.";
        c.pfCallback = wait_cb;
        c.lpCallbackData = reinterpret_cast<LONG_PTR>(&w);
        tdi(&c, nullptr, nullptr, nullptr);
        if (w.result.empty()) return 0;   // cancelled (the look inside finishes by itself and is remembered)
        v = mj::Value{};
        mj::parse(w.result, v);
    }
    if (!v.is_obj() || !v.boolean("ok", false)) {
        const std::string e = v.is_obj() ? v.str("error") : std::string();
        return ask(L"WSM couldn't look inside " + name + (e.empty() ? L"." : L": " + widen(e) + L".") + L"\n\nInstall it anyway?") ? install(file) : 0;
    }

    wsm::library::InspectResult ir;
    if (const mj::Value* items = v.get("items"); items && items->is_arr())
        for (auto& x : items->a)
            if (x.is_obj()) ir.items.push_back({x.str("kind"), x.str("id"), x.str("name"), x.str("version"), x.str("path"), x.str("icon")});
    if (ir.items.empty()) return ask(L"WSM found no app in " + name + L".\n\nTry to install it anyway?") ? install(file) : 0;
    std::vector<wsm::library::Installed> have;
    mj::Value lib;
    if (mj::parse(get("/api/library"), lib) && lib.is_obj())
        if (const mj::Value* apps = lib.get("apps"); apps && apps->is_arr())
            for (auto& a : apps->a) if (a.is_obj()) have.push_back({a.str("id"), a.str("version")});
    const auto view = wsm::library::confirm_view(ir, have, utf8(name));

    std::wstring body;
    for (auto& l : view.lines) body += (body.empty() ? L"" : L"\n") + std::wstring(L"• ") + widen(l);
    const std::wstring heading = widen(view.heading);
    const TASKDIALOG_BUTTON open_buttons[] = {{100, L"Open"}, {101, L"Install again"}};
    const TASKDIALOG_BUTTON install_buttons[] = {{101, L"Install"}};
    TASKDIALOGCONFIG c{};
    c.cbSize = sizeof(c);
    c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    c.dwCommonButtons = TDCBF_CANCEL_BUTTON;
    c.pszWindowTitle = L"WSM";
    c.pszMainInstruction = heading.c_str();
    c.pszContent = body.c_str();
    c.pButtons = view.already ? open_buttons : install_buttons;
    c.cButtons = view.already ? 2 : 1;
    c.nDefaultButton = view.already ? 100 : 101;
    if (view.runs_package) c.pszFooter = L"Installer packages run in macOS with administrator rights.";
    HICON icon = view.icon.empty() ? nullptr
               : static_cast<HICON>(LoadImageW(nullptr, widen(view.icon).c_str(), IMAGE_ICON, 64, 64, LR_LOADFROMFILE));
    if (icon) { c.dwFlags |= TDF_USE_HICON_MAIN; c.hMainIcon = icon; }
    int pressed = 0;
    tdi(&c, &pressed, nullptr, nullptr);
    if (icon) DestroyIcon(icon);
    if (pressed == 101) return install(file);
    if (pressed == 100 && !view.open_id.empty()) {
        AllowSetForegroundWindow(ASFW_ANY);
        const std::string o = post("/api/apps/launch", view.open_id);
        if (o.find("\"ok\":false") != std::string::npos) { error_box(widen(json_field(o, "error"))); return 1; }
    }
    return 0;
}
