# Run in an ELEVATED PowerShell (admin), once. Excludes the folder shared with the Mac from Windows Defender real-time scanning.
# Why: the first read of any new or changed file costs 10-100 ms in Defender's file filter; excluded, the Mac's first touch is as fast as a repeat.
# Trade-off: files in that folder are not scanned when read/written (they still are by scheduled/full scans unless excluded there too).
param([Parameter(Mandatory)][string]$Folder)
Add-MpPreference -ExclusionPath $Folder
Get-MpPreference | Select-Object -ExpandProperty ExclusionPath
