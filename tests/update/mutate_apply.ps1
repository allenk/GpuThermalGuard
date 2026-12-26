# Injected defects in the update script: each must turn its scenario in
# apply_test.ps1 red. A defect that stays green is one the tests cannot see.
# Each runs in a process of its own, a few at a time.
param(
    [Parameter(Mandatory = $true)][string]$Standin,
    [Parameter(Mandatory = $true)][string]$Overlay,
    [string]$Tool
)
$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$original = [IO.File]::ReadAllText((Join-Path $here '..\..\src\update\apply-update.ps1'))
$nl = if ($original.Contains("`r`n")) { "`r`n" } else { "`n" }
$mutants = @(
    @{ name = 'no hash re-check'; scenario = 'tamper'
       find = 'if ($bytes.Length -ne [long]$file.size -or (Get-Sha256 $bytes) -ne $file.sha256) {'
       replace = 'if ($false) {' }
    @{ name = 'no rollback'; scenario = 'crash'
       find = "`$script:phase = 'rolling_back'${nl}Undo-Swap"
       replace = "Finish 'failed' 'no rollback' `$planData.old" }
    @{ name = 'loaded before the mutex'; scenario = 'busy'
       find = "`$owned = `$false"
       replace = "Write-Json `$loadedPath @{ pid = `$PID }${nl}`$owned = `$false" }
    @{ name = 'copy instead of bytes'; scenario = 'motw'
       find = '[IO.File]::WriteAllBytes($target, $file.bytes)'
       replace = '[IO.File]::Copy(($planData.files | Where-Object name -eq $file.name).staged, $target)' }
    @{ name = 'no wait for exit'; scenario = 'hang'
       find = 'if (-not $process.WaitForExit($left)) {'
       replace = 'if ($false) {' }
    @{ name = 'cleared before ready'; scenario = 'crash'
       find = "if (Start-Build 'the new build') {"
       replace = "foreach (`$file in `$payload) { Remove-Leftovers `$file.name }${nl}if (Start-Build 'the new build') {" }
)
if ($Tool) {
    $mutants += @{ name = 'only this update cleared'; scenario = 'tool'
       find = '\.(old|old-[0-9]+|bad-[0-9]+)$'
       replace = '\.old$' }
    $mutants += @{ name = 'similar names cleared'; scenario = 'tool'
       find = '\.(old|old-[0-9]+|bad-[0-9]+)$'
       replace = '\.(old|bad)' }
}
$atOnce = 4
$work = Join-Path ([IO.Path]::GetTempPath()) "gtg-update-mutants-$PID"
New-Item -ItemType Directory -Path $work -Force | Out-Null
$silent = 0
try {
    foreach ($mutant in $mutants) {
        if (-not $original.Contains($mutant.find)) { throw "mutant '$($mutant.name)' does not apply" }
        $dir = Join-Path $work ($mutant.name -replace ' ', '-')
        New-Item -ItemType Directory -Path $dir | Out-Null
        $file = Join-Path $dir 'apply-update.ps1'
        [IO.File]::WriteAllText($file, $original.Replace($mutant.find, $mutant.replace))
        while (@($mutants | Where-Object { $_.run -and -not $_.run.HasExited }).Count -ge $atOnce) {
            Start-Sleep -Milliseconds 100
        }
        $env:GTG_STANDIN_SCRIPT = $file
        $start = New-Object Diagnostics.ProcessStartInfo
        $start.FileName = (Get-Process -Id $PID).Path
        $start.Arguments = '-NoProfile -ExecutionPolicy Bypass -File "{0}" -Standin "{1}" -Overlay "{2}" -Only {3} -Sandbox "{4}"' -f `
            (Join-Path $here 'apply_test.ps1'), $Standin, $Overlay, $mutant.scenario, (Join-Path $dir 'sandbox')
        if ($Tool) { $start.Arguments += " -Tool `"$Tool`"" }
        $start.UseShellExecute = $false
        $start.CreateNoWindow = $true
        $start.RedirectStandardOutput = $true
        $mutant.run = [Diagnostics.Process]::Start($start)
        $mutant.said = $mutant.run.StandardOutput.ReadToEndAsync()
    }
    foreach ($mutant in $mutants) {
        $line = ($mutant.said.Result -split "`n" | Where-Object { $_ -match 'checks, \d+ failed' }) -join ''
        $mutant.run.WaitForExit()
        # Red is a scenario that ran and failed, not one that could not run.
        $red = $line -match 'checks, [1-9]\d* failed'
        if (-not $red) { $silent++ }
        '{0} {1,-25} {2,-7} {3}' -f $(if ($red) { 'red ' } else { 'MISS' }), $mutant.name, $mutant.scenario, $line.Trim()
    }
} finally {
    Remove-Item Env:GTG_STANDIN_SCRIPT -ErrorAction SilentlyContinue
    Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
"{0} of {1} defects went unseen" -f $silent, $mutants.Count
if ($silent) { exit 1 }
