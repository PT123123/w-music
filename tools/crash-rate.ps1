param(
    [Parameter(Mandatory = $true)][string]$Exe,
    [int]$Runs = 3,
    [int]$SettleSeconds = 40
)

$ErrorActionPreference = 'Stop'
$diag = Join-Path $env:LOCALAPPDATA 'w-music\diag.log'

function Get-DiagLength { if (Test-Path $diag) { (Get-Item $diag).Length } else { 0 } }
function Get-WerCount {
    @(Get-WinEvent -FilterHashtable @{LogName='Application'; Id=1000; StartTime=(Get-Date).AddHours(-1)} `
        -ErrorAction SilentlyContinue | Where-Object { $_.Message -match 'w-music' }).Count
}

# Nothing may still hold the single-instance mutex.
for ($i = 0; $i -lt 40; $i++) {
    $busy = Get-Process w-music -ErrorAction SilentlyContinue
    if (-not $busy) { break }
    Write-Output "waiting for w-music to exit: $($busy.Id -join ',')"
    Start-Sleep -Milliseconds 500
}

for ($n = 1; $n -le $Runs; $n++) {
    $before = Get-DiagLength
    $werBefore = Get-WerCount
    $proc = Start-Process -FilePath $Exe -PassThru
    $pid_ = $proc.Id

    $deadline = (Get-Date).AddSeconds(30)
    $hwnd = [IntPtr]::Zero
    while ((Get-Date) -lt $deadline) {
        Start-Sleep -Milliseconds 500
        $p = Get-Process -Id $pid_ -ErrorAction SilentlyContinue
        if (-not $p) { break }
        $p.Refresh()
        if ($p.MainWindowHandle -ne [IntPtr]::Zero) { $hwnd = $p.MainWindowHandle; break }
    }

    if ($hwnd -eq [IntPtr]::Zero) {
        Write-Output "run $n : NO_WINDOW"
        if (-not (Get-Process -Id $pid_ -ErrorAction SilentlyContinue)) {
            Write-Output "run $n : exited_early code=$($proc.ExitCode)"
        }
        continue
    }

    $alive = $true
    $deadline = (Get-Date).AddSeconds($SettleSeconds)
    while ((Get-Date) -lt $deadline) {
        Start-Sleep -Milliseconds 1000
        if (-not (Get-Process -Id $pid_ -ErrorAction SilentlyContinue)) { $alive = $false; break }
    }

    if ($alive) {
        $p = Get-Process -Id $pid_ -ErrorAction SilentlyContinue
        $null = $p.CloseMainWindow()
        if (-not $p.WaitForExit(20000)) {
            # The app hides to the tray on close, so the window never goes away and
            # the process has to be killed. That kill is what produces the
            # 0xC000027B WER record -- a harness artifact, not an app crash.
            Stop-Process -Id $pid_ -Force
            $p.WaitForExit(10000)
            Write-Output "run $n : ALIVE after ${SettleSeconds}s -> force-killed (hides to tray)"
        }
        else {
            Write-Output "run $n : ALIVE after ${SettleSeconds}s -> closed cleanly"
        }
    }
    else {
        $proc.WaitForExit(5000) | Out-Null
        Write-Output "run $n : DIED exit=$($proc.ExitCode)"
    }

    # Pull the diag lines this run appended.
    $after = Get-DiagLength
    if ($after -gt $before) {
        $fs = [IO.File]::Open($diag, 'Open', 'Read', 'ReadWrite')
        $fs.Seek($before, 'Begin') | Out-Null
        $sr = New-Object IO.StreamReader($fs, [Text.Encoding]::UTF8)
        $new = $sr.ReadToEnd()
        $sr.Close(); $fs.Close()
        $hits = ($new -split "`r?`n") | Where-Object { $_ -match 'unhandled exception|handled:|rescan scanned|app start' }
        foreach ($h in $hits) { Write-Output "    diag: $h" }
    }
    Start-Sleep -Seconds 2
    $werAfter = Get-WerCount
    Write-Output "    wer_events: +$($werAfter - $werBefore)"
}
