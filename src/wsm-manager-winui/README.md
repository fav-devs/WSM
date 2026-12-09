# WSM Manager (WinUI 3)

Native Windows 11 rewrite of the Manager, same layout approach as PowerToys Settings: `NavigationView`, Mica, title-bar search,
`SettingsCard` pages. It talks to wsmd on 127.0.0.1:17421 using the same endpoints as `src/wsm-manager`.

Build (needs the .NET 9 SDK, nothing else): `dotnet build -c Release -p:Platform=x64`
Run: `bin\x64\Release\net9.0-windows10.0.19041.0\win-x64\WsmManagerWinUI.exe`

Pages so far: Apps, Desktop, Files, Performance, Settings. Not yet ported: setup wizard, app install, resource profiles,
command palette, runtime password bridge, tray/overlay. Tested only by launching against the live daemon and looking at Apps;
the other pages build but have not been clicked through.
