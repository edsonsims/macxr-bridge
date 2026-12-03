# MacXR Bridge - adds the Unity package (com.macxrbridge.xr) to a Unity project as a local "file:" package.
# Usage: powershell -ExecutionPolicy Bypass -File scripts\windows\add-unity-package.ps1 -Project C:\path\to\UnityProject
# Then in Unity: Window > MacXR Bridge > Setup & Diagnostics.
param([Parameter(Mandatory = $true)][string]$Project)
. "$PSScriptRoot\common.ps1"

$manifest = Join-Path $Project 'Packages\manifest.json'
if (-not (Test-Path $manifest)) { Write-Bad "not a Unity project (no Packages\manifest.json): $Project"; exit 1 }
if (-not (Test-Path (Join-Path $MxbPackage 'package.json'))) { Write-Bad "package not found at $MxbPackage"; exit 1 }

# Unity resolves "file:" relative to the Packages folder; forward slashes work on every platform.
$packagesDir = (Resolve-Path (Join-Path $Project 'Packages')).Path.TrimEnd('\') + '\'
$base = New-Object System.Uri($packagesDir)
$target = New-Object System.Uri($MxbPackage)
$relative = [System.Uri]::UnescapeDataString($base.MakeRelativeUri($target).ToString())
if ($relative -match '^file:') { $relative = $MxbPackage.Replace('\', '/') }   # another drive: absolute path
$dependency = "file:$relative"

# Edit the text (keeps the file's own formatting): replace the entry, or add it at the top of "dependencies".
$text = [System.IO.File]::ReadAllText($manifest)
$entry = '"com.macxrbridge.xr": "' + $dependency + '"'
if ($text -match '"com\.macxrbridge\.xr"\s*:\s*"[^"]*"') {
    $text = [regex]::Replace($text, '"com\.macxrbridge\.xr"\s*:\s*"[^"]*"', [System.Text.RegularExpressions.MatchEvaluator] { param($m) $entry })
} elseif ($text -match '"dependencies"\s*:\s*\{\s*\}') {
    $re = New-Object System.Text.RegularExpressions.Regex('"dependencies"\s*:\s*\{\s*\}')
    $text = $re.Replace($text, [System.Text.RegularExpressions.MatchEvaluator] { param($m) '"dependencies": {' + "`n    " + $entry + "`n  }" }, 1)
} elseif ($text -match '"dependencies"\s*:\s*\{') {
    $re = New-Object System.Text.RegularExpressions.Regex('"dependencies"\s*:\s*\{')
    $text = $re.Replace($text, [System.Text.RegularExpressions.MatchEvaluator] { param($m) $m.Value + "`n    " + $entry + "," }, 1)
} else {
    Write-Bad 'manifest.json has no "dependencies" object'; exit 1
}
[System.IO.File]::WriteAllText($manifest, $text, (New-Object System.Text.UTF8Encoding $false))
Write-Ok "com.macxrbridge.xr -> $dependency"
Write-Info 'In Unity: Window > MacXR Bridge > Setup & Diagnostics, then Play with the Quest on Quest Link.'
