# MacXR Bridge - keeps the Quest's proximity sensor "closed" while the headset is off your head, so it keeps running
# during unattended replays and tests. Resends prox_close every few seconds; Ctrl+C to stop
# (then the headset sleeps normally again after a while, or run: adb shell am broadcast -a com.oculus.vrpowermanager.automation_disable).
#   powershell -ExecutionPolicy Bypass -File scripts\windows\keep-awake.ps1
param([int]$Seconds = 5)
. "$PSScriptRoot\common.ps1"
$adb = Find-Adb
if (-not $adb) { Write-Bad 'adb not found (Android SDK platform-tools or Meta Quest Developer Hub)'; exit 1 }
Write-Info "keeping the headset awake with $adb (Ctrl+C to stop)"
while ($true) {
    & $adb shell am broadcast -a com.oculus.vrpowermanager.prox_close | Out-Null
    Start-Sleep -Seconds $Seconds
}
