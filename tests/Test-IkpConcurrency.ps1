[CmdletBinding()]
param(
    [ValidateRange(1, 100000)]
    [int]$RequestCount = 1000,

    [ValidateRange(1, 64)]
    [int]$ClientCount = 4,

    [ValidateRange(0, 4000000000)]
    [long]$FirstImageId = 10000
)

$ErrorActionPreference = 'Stop'

function Send-IkpFrame(
    $Peer,
    [uint32]$Type,
    [uint32]$RequestId,
    [uint32]$ImageId,
    [uint32]$Width,
    [uint32]$Height,
    [byte[]]$Payload = @()
) {
    [uint32[]]$fields = @(
        0x494B5001, $Type, $RequestId, $ImageId,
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

    if ($fields[0] -ne 0x494B5001 -or $fields[7] -gt 16777216) {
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
        $stream.ReadTimeout = 30000
        $stream.WriteTimeout = 30000

        [pscustomobject]@{
            Client = $client
            Stream = $stream
            Reader = [System.IO.BinaryReader]::new($stream)
        }
    }
    catch {
        $client.Dispose()
        throw
    }
}

function Assert-ImageResponse($Peer, [uint32]$RequestId, [uint32]$ImageId) {
    $reply = Read-IkpHeader $Peer

    if ($reply.Type -ne 11 -or $reply.RequestId -ne $RequestId -or
        $reply.ImageId -ne $ImageId -or $reply.Status -ne 0 -or
        $reply.Width -ne 8 -or $reply.Height -ne 8 -or $reply.Size -ne 64) {
        throw (
            "Unexpected response for request $RequestId, image $ImageId. " +
            "Received type=$($reply.Type), request=$($reply.RequestId), " +
            "image=$($reply.ImageId), status=$($reply.Status), " +
            "size=$($reply.Width)x$($reply.Height), bytes=$($reply.Size)."
        )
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
}

$peers = @()
$sent = 0
$verified = 0
$failure = $null
$timer = [System.Diagnostics.Stopwatch]::new()
$credentials = [System.Text.Encoding]::ASCII.GetBytes('demodemo')

try {
    for ($i = 0; $i -lt $ClientCount; $i++) {
        $peer = Open-IkpClient
        $peers += $peer

        Send-IkpFrame $peer 1 1 0 4 4 $credentials
        $reply = Read-IkpHeader $peer

        if ($reply.Type -ne 2 -or $reply.RequestId -ne 1 -or
            $reply.ImageId -ne 0 -or $reply.Status -ne 0 -or $reply.Size -ne 0) {
            throw "Login failed for client $($i + 1). Status: $($reply.Status)."
        }
    }

    Write-Host "Starting $RequestCount requests over $ClientCount client connections."
    $timer.Start()

    for ($offset = 0; $offset -lt $RequestCount; $offset += $ClientCount) {
        $batchSize = [Math]::Min($ClientCount, $RequestCount - $offset)

        # Send one request on each connection before reading any response.
        for ($i = 0; $i -lt $batchSize; $i++) {
            $requestId = 2 + $offset + $i
            $imageId = $FirstImageId + $offset + $i

            Send-IkpFrame $peers[$i] 3 $requestId $imageId 8 8
            $sent++
        }

        for ($i = 0; $i -lt $batchSize; $i++) {
            $requestId = 2 + $offset + $i
            $imageId = $FirstImageId + $offset + $i

            Assert-ImageResponse $peers[$i] $requestId $imageId
            $verified++
        }
    }
}
catch {
    $failure = $_
}
finally {
    $timer.Stop()

    foreach ($peer in $peers) {
        $peer.Reader.Dispose()
        $peer.Client.Dispose()
    }
}

$seconds = $timer.Elapsed.TotalSeconds
$throughput = 0.0

if ($seconds -gt 0) {
    $throughput = $verified / $seconds
}

Write-Host ''
Write-Host "Client connections: $ClientCount"
Write-Host "Planned requests: $RequestCount"
Write-Host "Sent requests: $sent"
Write-Host "Verified responses: $verified"
Write-Host "Sent without verified response: $($sent - $verified)"
Write-Host ('Elapsed after login: {0:F3} s' -f $seconds)
Write-Host ('Verified requests per second: {0:F2}' -f $throughput)

if ($null -ne $failure) {
    throw "FAIL: $($failure.Exception.Message)"
}

Write-Host 'PASS: all requests were successfully verified.' -ForegroundColor Green