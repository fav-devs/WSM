#!/bin/sh
# Type-checks the WinUI Manager (src/wsm-manager-winui) off Windows and runs the unit tests of its pure parts.
#   sh tests/manager-winui/check.sh      exit 0 ok, 1 errors, 77 skipped (no dotnet)
# 1. Compiles every .cs of the app against the real WinUI and CommunityToolkit assemblies (NuGet, reference only),
#    with the XAML compiler replaced by xaml_stubs.py: x:Name fields, InitializeComponent, and each XAML event
#    handler subscribed to its event. Finds C# errors, unknown x:Names, wrong handlers. Not a real build: XAML
#    markup itself (resources, bindings, layout) is only checked for being well-formed XML.
# 2. Builds and runs tests/manager-winui/unit (MacApps.cs: what the Running page and the guest-tools row show).
# Needs: the .NET 8 SDK or later (apt install dotnet-sdk-8.0), python3, and nuget.org on the first run.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../../src/wsm-manager-winui" && pwd)
if ! command -v dotnet >/dev/null 2>&1; then echo "winui check skipped: needs the .NET SDK"; exit 77; fi
TMP=$(mktemp -d "${TMPDIR:-/tmp}/wsm-winui.XXXXXX")
# shellcheck disable=SC2329  # used by the trap below
cleanup() { case "$TMP" in */wsm-winui.*) rm -rf -- "$TMP" ;; esac; }
trap cleanup EXIT INT TERM
export DOTNET_CLI_TELEMETRY_OPTOUT=1 DOTNET_NOLOGO=1 DOTNET_SKIP_FIRST_TIME_EXPERIENCE=1
fail=0

python3 -I "$HERE/xaml_stubs.py" "$SRC" "$TMP/stubs"
# The same package versions as WsmManager.csproj.
ver() { sed -n "s/.*Include=\"$1\" Version=\"\([^\"]*\)\".*/\1/p" "$SRC/WsmManager.csproj"; }
cat >"$TMP/check.csproj" <<PROJ
<Project Sdk="Microsoft.NET.Sdk">
  <PropertyGroup>
    <TargetFramework>net8.0-windows10.0.19041.0</TargetFramework>
    <EnableWindowsTargeting>true</EnableWindowsTargeting>
    <OutputType>Library</OutputType>
    <RootNamespace>WsmManager</RootNamespace>
    <ImplicitUsings>enable</ImplicitUsings>
    <Nullable>enable</Nullable>
    <EnableDefaultCompileItems>false</EnableDefaultCompileItems>
    <NoWarn>\$(NoWarn);CA1416</NoWarn>
  </PropertyGroup>
  <ItemGroup>
    <Compile Include="$SRC/**/*.cs" Exclude="$SRC/bin/**;$SRC/obj/**" />
    <Compile Include="$TMP/stubs/*.cs" />
    <PackageReference Include="Microsoft.WindowsAppSDK" Version="$(ver Microsoft.WindowsAppSDK)" ExcludeAssets="build;buildTransitive" />
    <PackageReference Include="CommunityToolkit.WinUI.Controls.SettingsControls" Version="$(ver CommunityToolkit.WinUI.Controls.SettingsControls)" ExcludeAssets="build;buildTransitive" />
  </ItemGroup>
</Project>
PROJ
echo "== WinUI Manager: type check"
if dotnet build "$TMP/check.csproj" -nologo -v q -clp:NoSummary >"$TMP/build.txt" 2>&1; then
    echo "winui type check ok"
else
    grep -E "error [A-Z]+[0-9]+" "$TMP/build.txt" | sed "s|$SRC/||" | sort -u
    echo "FAILED: winui type check"; fail=1
fi

echo "== WinUI Manager: unit tests"
cp -R "$HERE/unit" "$TMP/unit"
if dotnet run --project "$TMP/unit/unit.csproj" -p:WinUiSrc="$SRC" -nologo -v q -- 2>&1; then :; else echo "FAILED: winui unit tests"; fail=1; fi
exit "$fail"
