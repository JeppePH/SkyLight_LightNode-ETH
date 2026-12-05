<#
.SYNOPSIS
  Refresh-rate test for every universes-per-output (UPO) setting of a connected node.

.DESCRIPTION
  Sends BENCH over the node's USB serial port. The firmware then measures, for UPO 1..4
  (170 / 340 / 510 / 680 LEDs per strip):
    A) the fastest the LEDs can be refreshed (back-to-back OctoWS2811 show() for 1 s)
    B) what the node's own scheduler delivers at the configured Update Speed (2 s)
  and restarts. This script prints a table and checks:
    1. measured frame time == physical limit  (ledsPerStrip * 30 us + 300 us reset), +-3 %
    2. scheduler rate    == min(configured rate as the firmware schedules it, physical max), +-5 %
  Exit code 0 = all checks passed, 1 = a check failed, 2 = no result from the node.

  The LEDs stay black during the test and the node is unresponsive on the network for ~15 s.
  It refuses to run while Art-Net data is flowing (stop the stream first).

.PARAMETER Port
  Serial port of the node (default COM6).

.EXAMPLE
  .\tools\refresh_test.ps1 -Port COM6
#>
param(
    [string]$Port = 'COM6',
    [int]$TimeoutSec = 60
)

[System.Threading.Thread]::CurrentThread.CurrentCulture = [System.Globalization.CultureInfo]::InvariantCulture

$sp = New-Object System.IO.Ports.SerialPort $Port, 115200
$sp.DtrEnable = $true   # Teensy USB serial only talks while DTR is asserted
$sp.ReadTimeout = 200
try { $sp.Open() } catch {
    Write-Host "Cannot open $Port : $($_.Exception.Message)" -ForegroundColor Red
    Write-Host "(close any serial monitor / program that holds the port)"
    exit 2
}

# drop whatever the node printed before we got here, then ask for the benchmark.
# Opening the port can leave stray bytes in the node's one-line command buffer, so send an empty
# line first (it just clears that buffer) before the actual command.
Start-Sleep -Milliseconds 500
[void]$sp.ReadExisting()
$sp.Write("`r`n")
Start-Sleep -Milliseconds 200
$sp.Write("BENCH`r`n")

$rows = @()
$lines = New-Object System.Collections.Generic.List[string]
$done = $false
$refused = $false
$deadline = (Get-Date).AddSeconds($TimeoutSec)
$buf = ''
while ((Get-Date) -lt $deadline -and -not $done -and -not $refused) {
    try { $buf += $sp.ReadExisting() } catch {}
    while (($i = $buf.IndexOf("`n")) -ge 0) {
        $line = $buf.Substring(0, $i).Trim()
        $buf = $buf.Substring($i + 1)
        if (-not $line) { continue }
        $lines.Add($line)
        if ($line -like '*refused*')  { $refused = $true }
        if ($line -like 'BENCH-DONE*') { $done = $true }
        if ($line -like 'BENCH,*') {
            $f = $line.Split(',')
            $rows += [pscustomobject]@{
                Upo = [int]$f[1]; Leds = [int]$f[2]; AvgUs = [int]$f[3]; MinUs = [int]$f[4]; MaxUs = [int]$f[5]
                TheoryUs = [int]$f[6]; MaxHz = [double]$f[7] / 100.0; Target = [int]$f[8]; PacedHz = [double]$f[9] / 100.0
            }
        }
    }
    Start-Sleep -Milliseconds 100
}
try { $sp.Close() } catch {}

if ($refused) {
    Write-Host ($lines | Where-Object { $_ -like '*refused*' } | Select-Object -First 1) -ForegroundColor Yellow
    exit 2
}
if ($rows.Count -ne 4 -or -not $done) {
    Write-Host "No complete result from the node ($($rows.Count) of 4 rows, done=$done). Raw output:" -ForegroundColor Red
    $lines | ForEach-Object { Write-Host "  $_" }
    Write-Host "Is this firmware new enough to know the BENCH command? Is $Port the node?"
    exit 2
}

# ---- report + checks ----
$target = $rows[0].Target
$fail = 0
Write-Host ""
Write-Host ("Refresh-rate test   (configured Update Speed = {0} Hz)" -f $target)
Write-Host ("{0,-4} {1,9} {2,12} {3,12} {4,10} {5,12} {6,12}  {7}" -f 'UPO', 'LEDs/out', 'frame (us)', 'physical us', 'max Hz', 'scheduled Hz', 'expected Hz', 'result')
foreach ($r in $rows) {
    # what latchIfDue asks for: integer-millisecond period, so 60 Hz -> 16 ms -> 62.5 Hz
    $periodMs = [math]::Floor(1000 / $r.Target)
    if ($periodMs -lt 1) { $periodMs = 1 }
    $asked = 1000.0 / $periodMs
    $expected = [math]::Min($asked, $r.MaxHz)

    $okA = ([math]::Abs($r.AvgUs - $r.TheoryUs) / $r.TheoryUs) -le 0.03
    $okB = ([math]::Abs($r.PacedHz - $expected) / $expected) -le 0.05
    $res = if ($okA -and $okB) { 'PASS' } else { 'FAIL'; $fail++ }
    $note = ''
    if (-not $okA) { $note += ' [frame time off the physical limit]' }
    if (-not $okB) { $note += ' [scheduler rate off]' }
    if ($r.MaxHz -lt $asked) { $note += ' [target above the physical max: capped]' }
    Write-Host ("{0,-4} {1,9} {2,12} {3,12} {4,10:N1} {5,12:N1} {6,12:N1}  {7}{8}" -f $r.Upo, $r.Leds, $r.AvgUs, $r.TheoryUs, $r.MaxHz, $r.PacedHz, $expected, $res, $note)
}

Write-Host ""
Write-Host "Highest Update Speed each UPO can really deliver:"
foreach ($r in $rows) {
    Write-Host ("  UPO {0} ({1} LEDs/output): {2} Hz   (frame jitter {3}..{4} us)" -f $r.Upo, $r.Leds, [math]::Floor($r.MaxHz), $r.MinUs, $r.MaxUs)
}
$low = $rows | Where-Object { $_.MaxHz -lt $target }
if ($low) {
    Write-Host ""
    Write-Host ("NOTE: at {0} Hz the node cannot keep up with UPO {1} - lower the Update Speed to <= {2} Hz there." -f $target, (($low | ForEach-Object { $_.Upo }) -join ', '), [math]::Floor(($low | Measure-Object MaxHz -Minimum).Minimum)) -ForegroundColor Yellow
}

Write-Host ""
if ($fail -eq 0) { Write-Host "ALL CHECKS PASSED" -ForegroundColor Green; exit 0 }
Write-Host "$fail UPO setting(s) FAILED" -ForegroundColor Red
exit 1
