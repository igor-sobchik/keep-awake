# Lease / RAII checks for KeepAwake. Run from the repo root after build.cmd:
#   pwsh -File tests\lease-test.ps1
$ErrorActionPreference = 'Stop'
$cli = Join-Path $PSScriptRoot '..\bin\keepawake-cli.exe' | Resolve-Path
$fail = 0
function Check($name, $cond) {
    if ($cond) { Write-Host "PASS  $name" -ForegroundColor Green }
    else { Write-Host "FAIL  $name" -ForegroundColor Red; $script:fail++ }
}
function Status { & $cli status | ConvertFrom-Json }

# An MCP server process with an open stdin we control.
function Start-Mcp([int]$ownerPid) {
    $psi = [Diagnostics.ProcessStartInfo]::new($cli, 'mcp')
    $psi.RedirectStandardInput = $true
    $psi.RedirectStandardOutput = $true
    $psi.UseShellExecute = $false
    $psi.Environment['KEEPAWAKE_OWNER_PID'] = "$ownerPid"
    $p = [Diagnostics.Process]::Start($psi)
    $script:rpcId = 0
    Send-Rpc $p 'initialize' @{ protocolVersion = '2025-06-18'; capabilities = @{}; clientInfo = @{ name = 'test'; version = '1' } } | Out-Null
    return $p
}
function Send-Rpc($p, $method, $params) {
    $script:rpcId++
    $msg = @{ jsonrpc = '2.0'; id = $script:rpcId; method = $method; params = $params } | ConvertTo-Json -Depth 8 -Compress
    $p.StandardInput.WriteLine($msg)
    $p.StandardInput.Flush()
    return $p.StandardOutput.ReadLine() | ConvertFrom-Json
}
function Tool($p, $name, $arguments = @{}) {
    $r = Send-Rpc $p 'tools/call' @{ name = $name; arguments = $arguments }
    $text = $r.result.content[0].text
    $json = ($text -split "`n" | Select-Object -Last 1)
    return [pscustomobject]@{ isError = $r.result.isError; text = $text; status = $(try { $json | ConvertFrom-Json } catch { $null }) }
}
function Wait-Until([scriptblock]$cond, [int]$ms = 3000) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt $ms) { if (& $cond) { return $true }; Start-Sleep -Milliseconds 100 }
    return $false
}
function New-Owner { Start-Process pwsh -ArgumentList '-NoProfile', '-Command', 'Start-Sleep 600' -WindowStyle Hidden -PassThru }

& $cli off | Out-Null

# 1. take and release
$owner = New-Owner
$m = Start-Mcp $owner.Id
$r = Tool $m 'keep_awake_on' @{ reason = 'test: build' }
Check 'on: not an error' (-not $r.isError)
Check 'on: thisSession held' ($r.status.thisSession.held -eq $true)
Check 'on: lease owner + reason' ($r.status.leases[0].ownerPid -eq $owner.Id -and $r.status.leases[0].holds[0].reason -eq 'test: build')
Check 'on: active' ((Status).active)
$r = Tool $m 'keep_awake_status'
Check 'status: held' ($r.status.thisSession.held)
$r = Tool $m 'keep_awake_off'
Check 'off: released' (-not $r.status.thisSession.held -and -not $r.status.active)

# 2. MCP process killed -> lease dropped (connection closed)
Tool $m 'keep_awake_on' @{ minutes = 60 } | Out-Null
Check 'timed lease active' ((Status).leases[0].holds[0].durationMinutes -eq 60)
$m.Kill()
Check 'MCP killed: lease dropped' (Wait-Until { (Status).leases.Count -eq 0 })

# 3. owner process killed while the MCP server stays alive
$m = Start-Mcp $owner.Id
Tool $m 'keep_awake_on' | Out-Null
Check 'lease before owner exit' ((Status).leases.Count -eq 1)
$owner.Kill()
Check 'owner killed: lease dropped' (Wait-Until { (Status).leases.Count -eq 0 })
$r = Tool $m 'keep_awake_status'
Check 'owner killed: thisSession not held' (-not $r.status.thisSession.held)
$r = Tool $m 'keep_awake_on'
Check 'dead owner: on is an error' ($r.isError)
$m.Kill()

# 4. stdin closed (session ended normally)
$owner = New-Owner
$m = Start-Mcp $owner.Id
Tool $m 'keep_awake_on' | Out-Null
$m.StandardInput.Close()
Check 'stdin closed: MCP exits' ($m.WaitForExit(3000))
Check 'stdin closed: lease dropped' (Wait-Until { (Status).leases.Count -eq 0 })

# 5. manual switch is independent of leases
$m = Start-Mcp $owner.Id
& $cli on | Out-Null
Tool $m 'keep_awake_on' | Out-Null
$r = Tool $m 'keep_awake_off'
Check 'session off keeps manual on' ($r.status.active -and $r.status.manual.mode -eq 'indefinite')
& $cli off | Out-Null
Check 'manual off: inactive' (-not (Status).active)

# 6. bad arguments
$r = Tool $m 'keep_awake_on' @{ minutes = 301 }
Check 'minutes 301 rejected' ($r.isError)
$r = Tool $m 'keep_awake_on' @{ minutes = 0 }
Check 'minutes 0 rejected' ($r.isError)

# 7. Stop hook: blocks once when an ancestor of the hook holds a lease
$m.Kill(); $owner.Kill()
Wait-Until { (Status).leases.Count -eq 0 } | Out-Null
$m = Start-Mcp $PID   # this PowerShell is the hook's ancestor
Tool $m 'keep_awake_on' | Out-Null
$env:KEEPAWAKE_OWNER_PID = "$PID"
$out = '{"stop_hook_active":false}' | & $cli hook-stop
Check 'hook blocks with lease' (($out | ConvertFrom-Json).decision -eq 'block')
$out = '{"stop_hook_active":true}' | & $cli hook-stop
Check 'hook silent when stop_hook_active' ([string]::IsNullOrEmpty($out))
Tool $m 'keep_awake_off' | Out-Null
$out = '{"stop_hook_active":false}' | & $cli hook-stop
Check 'hook silent without lease' ([string]::IsNullOrEmpty($out))
Remove-Item Env:KEEPAWAKE_OWNER_PID
$m.Kill()

# 8. keyed holds: parallel pieces of work in one session
$owner = New-Owner
$m = Start-Mcp $owner.Id
Tool $m 'keep_awake_on' @{ key = 'tests'; reason = 'tests' } | Out-Null
Tool $m 'keep_awake_on' @{ key = 'build'; reason = 'build' } | Out-Null
$r = Tool $m 'keep_awake_on' @{ key = 'build'; reason = 'build again' }
Check 'same key replaces (2 holds)' ($r.status.thisSession.holds.Count -eq 2)
$r = Tool $m 'keep_awake_off' @{ key = 'tests' }
Check 'one key released, other keeps lease' ($r.status.thisSession.held -and $r.status.thisSession.holds[0].key -eq 'build')
$r = Tool $m 'keep_awake_off'
Check 'off without key leaves keyed hold' ($r.status.thisSession.held)
Tool $m 'keep_awake_on' | Out-Null
$r = Tool $m 'keep_awake_off' @{ all = $true }
Check 'all=true releases everything' (-not $r.status.thisSession.held -and -not $r.status.active)

# 9. per-hold screen: one agent's keep_screen_on=false does not affect others
Add-Type -Namespace W -Name P -MemberDefinition '[DllImport("powrprof.dll")] public static extern uint CallNtPowerInformation(int lvl, System.IntPtr i, uint il, out uint o, uint ol);' -ErrorAction SilentlyContinue
function DisplayRequired { $o = 0; [void][W.P]::CallNtPowerInformation(16, [IntPtr]::Zero, 0, [ref]$o, 4); ($o -band 2) -ne 0 }
$owner2 = New-Owner
$m2 = Start-Mcp $owner2.Id
$r = Tool $m 'keep_awake_on' @{ keep_screen_on = $false }
Check 'screen=false alone: screen not kept on' (-not $r.status.screenKeptOn -and -not (DisplayRequired))
Check 'screen=false did not change the user setting' ($r.status.keepScreenOn)
$r = Tool $m2 'keep_awake_on'
Check 'second session (default) keeps screen on' ($r.status.screenKeptOn -and (DisplayRequired))
Tool $m2 'keep_awake_off' | Out-Null
Check 'back to no screen' (-not (Status).screenKeptOn)
Tool $m 'keep_awake_off' | Out-Null
$m2.Kill(); $owner2.Kill()

# 10. CLI "on" never shortens
& $cli on 60 | Out-Null
$s = & $cli on 30 | ConvertFrom-Json
Check 'on 30 after on 60 keeps 60' ($s.manual.durationMinutes -eq 60 -and $s.note)
$s = & $cli on 90 | ConvertFrom-Json
Check 'on 90 extends' ($s.manual.durationMinutes -eq 90)
& $cli on | Out-Null
$s = & $cli on 15 | ConvertFrom-Json
Check 'timed after indefinite keeps indefinite' ($s.manual.mode -eq 'indefinite')
& $cli off | Out-Null

# 11. hook only matches its own session owner
Tool $m 'keep_awake_on' | Out-Null
$env:KEEPAWAKE_OWNER_PID = "$($owner.Id)"
$out = '{"stop_hook_active":false}' | & $cli hook-stop
Check 'hook blocks for own session' (($out | ConvertFrom-Json).decision -eq 'block')
$env:KEEPAWAKE_OWNER_PID = "$PID"
$out = '{"stop_hook_active":false}' | & $cli hook-stop
Check 'hook ignores other sessions' ([string]::IsNullOrEmpty($out))
Remove-Item Env:KEEPAWAKE_OWNER_PID
$m.Kill(); $owner.Kill()

Write-Host ""
if ($fail) { Write-Host "$fail check(s) failed" -ForegroundColor Red; exit 1 } else { Write-Host "all checks passed" -ForegroundColor Green }
