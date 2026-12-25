#requires -Version 5.1
<#
.SYNOPSIS
  72h soak 轮询：每 60 秒 GET /health，追加 CSV；uptime 回退记 REBOOT。

.EXAMPLE
  .\tools\soak_poll.ps1 -Device 192.168.1.50 -Hours 72 -OutFile .\soak-dual.csv

说明：
  - 默认账号 admin/admin123（HTTP Basic）；密码会出现在命令行历史，长期测试请改默认密码或在本机用安全方式传参。
  - 轮询失败最多重试 3 次（间隔 5 秒），仍失败写一行 event=POLL_FAIL，不退出。
  - 任务高水位来自 /health 的 tasks 对象，CSV 中压成 "name=value;..."；
    单位是 FreeRTOS StackType_t 字数（与 /health 一致）。
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)]
    [Alias("Host", "HostName")]
    [string]$Device,
    [int]$Port = 80,
    [string]$User = "admin",
    [string]$Password = "admin123",
    [string]$OutFile = "soak.csv",
    [int]$Hours = 72,
    [int]$IntervalSeconds = 60,
    [int]$TimeoutSeconds = 15,
    [int]$Retries = 3
)

$ErrorActionPreference = "Stop"

if ($Hours -le 0) { throw "-Hours 必须大于 0" }
if ($IntervalSeconds -lt 1) { $IntervalSeconds = 1 }
if ($Retries -lt 1) { $Retries = 1 }

$Device = $Device.Trim().TrimEnd("/")
if ($Device -match '^https?://') {
    $base = "$Device/health"
} else {
    $base = "http://${Device}:${Port}/health"
}
$auth = [Convert]::ToBase64String([Text.Encoding]::UTF8.GetBytes("${User}:${Password}"))
$headers = @{ Authorization = "Basic $auth" }

function Write-Row {
    param(
        [string]$Timestamp,
        [string]$Event,
        [object]$Health,
        [string]$ErrorText
    )
    $tasks = ""
    if ($null -ne $Health -and $null -ne $Health.tasks) {
        $tasks = (@($Health.tasks.PSObject.Properties | ForEach-Object {
            "$($_.Name)=$($_.Value)"
        }) -join ";")
    }
    $up = ""
    $free = ""
    $min = ""
    $largest = ""
    $reason = ""
    $code = ""
    $boot = ""
    if ($null -ne $Health) {
        $up = $Health.uptime_s
        $free = $Health.heap_free
        $min = $Health.heap_min
        $largest = $Health.heap_largest
        $reason = $Health.reset_reason
        $code = $Health.reset_code
        $boot = $Health.boot_count
    }
    $row = [pscustomobject][ordered]@{
        timestamp    = $Timestamp
        event        = $Event
        uptime_s     = $up
        heap_free    = $free
        heap_min     = $min
        heap_largest = $largest
        reset_reason = $reason
        reset_code   = $code
        boot_count   = $boot
        tasks        = $tasks
        error        = $ErrorText
    }
    if (Test-Path -LiteralPath $OutFile) {
        $row | Export-Csv -LiteralPath $OutFile -Append -NoTypeInformation -Encoding utf8 -WarningAction SilentlyContinue
    } else {
        $row | Export-Csv -LiteralPath $OutFile -NoTypeInformation -Encoding utf8 -WarningAction SilentlyContinue
    }
}

$deadline = (Get-Date).AddHours($Hours)
$lastUptime = $null
Write-Host "[soak] $base -> $OutFile（每 ${IntervalSeconds}s，共 ${Hours}h，Ctrl+C 停止）"

while ((Get-Date) -lt $deadline) {
    $health = $null
    $errText = ""
    for ($attempt = 1; $attempt -le $Retries; $attempt++) {
        try {
            $health = Invoke-RestMethod -Uri $base -Method Get -Headers $headers `
                                        -TimeoutSec $TimeoutSeconds
            $errText = ""
            break
        } catch {
            $errText = $_.Exception.Message
            if ($attempt -lt $Retries) {
                Start-Sleep -Seconds 5
            }
        }
    }

    $stamp = (Get-Date).ToString("o")
    if ($null -eq $health) {
        Write-Row -Timestamp $stamp -Event "POLL_FAIL" -Health $null -ErrorText $errText
        Write-Host "[soak] $stamp POLL_FAIL: $errText"
    } else {
        $uptime = [double]$health.uptime_s
        if ($null -ne $lastUptime -and $uptime -lt $lastUptime) {
            Write-Row -Timestamp $stamp -Event "REBOOT" -Health $health -ErrorText ""
            Write-Host ("[soak] {0} REBOOT（uptime {1}s -> {2}s, reset={3}, boot={4}）" -f `
                        $stamp, $lastUptime, $uptime, $health.reset_reason, $health.boot_count)
        } else {
            Write-Row -Timestamp $stamp -Event "OK" -Health $health -ErrorText ""
            Write-Host ("[soak] {0} uptime={1}s heap={2}/{3}/{4} boot={5}" -f `
                        $stamp, $health.uptime_s, $health.heap_free, $health.heap_min,
                        $health.heap_largest, $health.boot_count)
        }
        $lastUptime = $uptime
    }

    $left = ($deadline - (Get-Date)).TotalSeconds
    if ($left -gt 0) {
        $sleep = [Math]::Min($IntervalSeconds, [Math]::Ceiling($left))
        Start-Sleep -Seconds $sleep
    }
}

Write-Host "[soak] 完成：$OutFile"
