[CmdletBinding()]
param(
    [ValidateRange(1, 100)]
    [int]$Cycles = 5,

    [ValidateRange(1, 10000)]
    [int]$SessionsPerCycle = 100,

    [ValidateRange(1, 10000)]
    [int]$WarmupSessions = 20,

    [string]$OutputDirectory = (
        Join-Path ([Environment]::GetFolderPath('Desktop')) 'IKP-rezultati'
    ),

    [switch]$PauseForSnapshots
)

$ErrorActionPreference = 'Stop'

$magic = [uint32]0x494B5001
$firstImageId = [uint32]50000
$secondImageId = [uint32]50001
$credentials = [System.Text.Encoding]::ASCII.GetBytes('demodemo')

function Send-IkpFrame(
    $Peer,
    [uint32]$Type,
    [uint32]$RequestId,
    [uint32]$ImageId,
    [uint32]$Width = 0,
    [uint32]$Height = 0,
    [byte[]]$Payload = @()
) {
    [uint32[]]$fields = @(
        $magic, $Type, $RequestId, $ImageId,
        $Width, $Height, 0, $Payload.Length
    )

    $header = [byte[]]::new(32)

    for ($i = 0; $i -lt $fields.Length; $i++) {
        for ($j = 0; $j -lt 4; $j++) {
            $shift = 24 - 8 * $j
            $header[$i * 4 + $j] = [byte](($fields[$i] -shr $shift) -band 255)
        }
    }

    $Peer.Stream.Write($header, 0, $header.Length)

    if ($Payload.Length -gt 0) {
        $Peer.Stream.Write($Payload, 0, $Payload.Length)
    }
}

function Read-IkpHeader($Peer) {
    $header = $Peer.Reader.ReadBytes(32)

    if ($header.Length -ne 32) {
        throw 'The connection closed before the complete header arrived.'
    }

    $fields = [uint32[]]::new(8)

    for ($i = 0; $i -lt $fields.Length; $i++) {
        [uint64]$value = 0

        for ($j = 0; $j -lt 4; $j++) {
            $value = ($value -shl 8) + $header[$i * 4 + $j]
        }

        $fields[$i] = [uint32]$value
    }

    if ($fields[0] -ne $magic) {
        throw 'Invalid IKP header.'
    }

    [pscustomobject]@{
        Type      = $fields[1]
        RequestId = $fields[2]
        ImageId   = $fields[3]
        Width     = $fields[4]
        Height    = $fields[5]
        Status    = $fields[6]
        Size      = $fields[7]
    }
}

function Open-IkpClient {
    $client = [System.Net.Sockets.TcpClient]::new()

    try {
        $client.Connect('127.0.0.1', 5059)
        $stream = $client.GetStream()
        $stream.ReadTimeout = 15000
        $stream.WriteTimeout = 15000

        $peer = [pscustomobject]@{
            Client = $client
            Stream = $stream
            Reader = [System.IO.BinaryReader]::new($stream)
        }

        Send-IkpFrame $peer 1 1 0 4 4 $credentials
        $reply = Read-IkpHeader $peer

        if ($reply.Type -ne 2 -or $reply.RequestId -ne 1 -or
            $reply.ImageId -ne 0 -or $reply.Status -ne 0 -or
            $reply.Size -ne 0) {
            throw "Login failed. Status: $($reply.Status)."
        }

        $peer
    }
    catch {
        $client.Dispose()
        throw
    }
}

function Read-Image($Peer, [uint32]$RequestId, [uint32]$ImageId) {
    $reply = Read-IkpHeader $Peer

    if ($reply.Type -ne 11 -or $reply.RequestId -ne $RequestId -or
        $reply.ImageId -ne $ImageId -or $reply.Status -ne 0 -or
        $reply.Width -ne 8 -or $reply.Height -ne 8 -or
        $reply.Size -ne 64) {
        throw "Unexpected response for image $ImageId. Status: $($reply.Status)."
    }

    $pixels = $Peer.Reader.ReadBytes(64)

    if ($pixels.Length -ne 64) {
        throw "Incomplete payload for image $ImageId."
    }

    foreach ($pixel in $pixels) {
        if ($pixel -gt 9) {
            throw "Invalid pixel value in image $ImageId."
        }
    }

    [Convert]::ToBase64String($pixels)
}

function New-TestImage([uint32]$ImageId) {
    $peer = Open-IkpClient

    try {
        Send-IkpFrame $peer 3 2 $ImageId 8 8
        Read-Image $peer 2 $ImageId
    }
    finally {
        $peer.Client.Dispose()
    }
}

function Test-ImageSession([uint32]$ImageId, [string]$ExpectedPixels) {
    $peer = Open-IkpClient

    try {
        Send-IkpFrame $peer 4 2 $ImageId
        $receivedPixels = Read-Image $peer 2 $ImageId

        if ($receivedPixels -cne $ExpectedPixels) {
            throw "Retrieved pixels differ from the original image $ImageId."
        }
    }
    finally {
        $peer.Client.Dispose()
    }
}

function Measure-Resources(
    [int[]]$ProcessIds,
    [int]$Cycle,
    [int]$CompletedSessions
) {
    # Give LB connection handlers time to finish closing their sockets.
    Start-Sleep -Seconds 2

    foreach ($processId in $ProcessIds) {
        $process = Get-Process -Id $processId -ErrorAction Stop

        try {
            [pscustomobject]@{
                Cycle             = $Cycle
                CompletedSessions = $CompletedSessions
                Process           = $process.ProcessName
                PID               = $process.Id
                Handles           = $process.HandleCount
                PrivateBytes      = $process.PrivateMemorySize64
            }
        }
        finally {
            $process.Dispose()
        }
    }
}

$loadBalancers = @(Get-Process -Name LoadBalancer -ErrorAction SilentlyContinue)
$workers = @(Get-Process -Name Worker -ErrorAction SilentlyContinue | Sort-Object Id)

if ($loadBalancers.Count -ne 1 -or $workers.Count -ne 2) {
    throw 'Start exactly one LoadBalancer and two Workers before running this test.'
}

[int[]]$processIds = @($loadBalancers[0].Id, $workers[0].Id, $workers[1].Id)
Write-Host "LoadBalancer PID: $($processIds[0])"
Write-Host "Worker PIDs: $($processIds[1]), $($processIds[2])"

$null = New-Item -ItemType Directory -Path $OutputDirectory -Force
$timestamp = Get-Date -Format 'yyyyMMdd-HHmmss-fff'
$csvPath = Join-Path $OutputDirectory "IKP-resources-$timestamp.csv"

$expectedFirst = New-TestImage $firstImageId
$expectedSecond = New-TestImage $secondImageId

Write-Host "Warming up with $WarmupSessions sessions."

for ($i = 0; $i -lt $WarmupSessions; $i++) {
    if ($i % 2 -eq 0) {
        Test-ImageSession $firstImageId $expectedFirst
    }
    else {
        Test-ImageSession $secondImageId $expectedSecond
    }
}

$samples = @(Measure-Resources $processIds 0 0)
$samples | Export-Csv -LiteralPath $csvPath -NoTypeInformation -Encoding UTF8

if ($PauseForSnapshots) {
    $null = Read-Host 'Baseline recorded. Take UMDH snapshots, then press Enter'
}

$completed = 0

for ($cycle = 1; $cycle -le $Cycles; $cycle++) {
    for ($i = 0; $i -lt $SessionsPerCycle; $i++) {
        if ($completed % 2 -eq 0) {
            Test-ImageSession $firstImageId $expectedFirst
        }
        else {
            Test-ImageSession $secondImageId $expectedSecond
        }

        $completed++
    }

    $sample = @(Measure-Resources $processIds $cycle $completed)
    $samples += $sample
    $sample | Export-Csv -LiteralPath $csvPath -Append -NoTypeInformation -Encoding UTF8

    Write-Host "Cycle $cycle/$Cycles complete. Verified sessions: $completed."
}

$samples | Format-Table -AutoSize
Write-Host "CSV: $csvPath"
Write-Host "PASS: $completed sessions verified." -ForegroundColor Green

if ($PauseForSnapshots) {
    $null = Read-Host 'Final sample recorded. Take UMDH snapshots, then press Enter'
}