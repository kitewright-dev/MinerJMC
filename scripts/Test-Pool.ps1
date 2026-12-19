param(
    [Parameter(Mandatory = $true)][string]$HostName,
    [Parameter(Mandatory = $true)][int]$Port,
    [int]$TimeoutMs = 3000,
    [int]$Samples = 3
)

# Prints ONE integer: median TCP connect time in ms (DNS excluded, first
# warm-up connect discarded), or -1 if the pool is unreachable.
# Works on Windows PowerShell 5.1 and PowerShell 7.

function Test-Once([string]$Address, [int]$P, [int]$Timeout) {
    $c = New-Object Net.Sockets.TcpClient
    try {
        $sw = [Diagnostics.Stopwatch]::StartNew()
        $ar = $c.BeginConnect($Address, $P, $null, $null)
        if (-not $ar.AsyncWaitHandle.WaitOne($Timeout, $false)) { return -1 }
        $c.EndConnect($ar)          # throws if the connection was refused
        return [int]$sw.ElapsedMilliseconds
    } catch {
        return -1
    } finally {
        $c.Close()
    }
}

try {
    $addrs = [Net.Dns]::GetHostAddresses($HostName)
    $ip = $addrs | Where-Object { $_.AddressFamily -eq 'InterNetwork' } | Select-Object -First 1
    if (-not $ip) { $ip = $addrs | Select-Object -First 1 }
    if (-not $ip) { Write-Output -1; exit 0 }
    $target = $ip.ToString()
} catch {
    Write-Output -1
    exit 0
}

# warm-up (JIT + route cache) - not counted
$warm = Test-Once $target $Port $TimeoutMs
if ($warm -lt 0) { Write-Output -1; exit 0 }

$times = @()
for ($i = 0; $i -lt $Samples; $i++) {
    $t = Test-Once $target $Port $TimeoutMs
    if ($t -ge 0) { $times += $t }
}
if ($times.Count -eq 0) { Write-Output -1; exit 0 }

$sorted = $times | Sort-Object
Write-Output ([int]$sorted[[int][math]::Floor(($sorted.Count - 1) / 2)])
