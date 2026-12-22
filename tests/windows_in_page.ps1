param([Parameter(Mandatory)][string] $Probe, [string] $FullDiskPython)
$ErrorActionPreference = 'Stop'
$user = [Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
if (!$user.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) {
    throw 'The VHD test requires an elevated Windows session.'
}

$fixture = Join-Path ([IO.Path]::GetTempPath()) ("mapped-file-io-" + [guid]::NewGuid())
$mount = Join-Path $fixture 'volume'
$image = Join-Path $fixture 'test.vhd'
$commands = Join-Path $fixture 'diskpart.txt'
$null = New-Item -ItemType Directory -Path $mount -Force
try {
    @(
        "create vdisk file=`"$image`" maximum=64 type=expandable"
        "select vdisk file=`"$image`""
        'attach vdisk'
        'create partition primary'
        'format fs=ntfs quick label=mfio_test'
        "assign mount=`"$mount`""
    ) | Set-Content -LiteralPath $commands -Encoding Default
    diskpart.exe /s $commands
    if ($LASTEXITCODE) { throw "DiskPart failed with exit code $LASTEXITCODE" }

    if ($FullDiskPython) {
        $work = New-Item -ItemType Directory -Path (Join-Path $mount 'full-disk')
        Push-Location $work.FullName
        try {
            & $FullDiskPython (Join-Path $PSScriptRoot 'full_disk.py') --mounted $Probe
            if ($LASTEXITCODE) { throw "Full-disk probe failed with exit code $LASTEXITCODE" }
        } finally {
            Pop-Location
        }
        return
    }

    $path = Join-Path $mount 'sample.bin'
    $bytes = New-Object byte[] (8MB)
    $bytes[4MB] = 65
    foreach ($role in 'caller', 'worker') {
        [IO.File]::WriteAllBytes($path, $bytes)
        # Start with a cold view so the target page needs backing I/O.
        $null = Dismount-DiskImage -ImagePath $image
        $null = Mount-DiskImage -ImagePath $image -NoDriveLetter
        & $Probe $image $path $role
        if ($LASTEXITCODE) { throw "Paging probe failed with exit code $LASTEXITCODE" }
        if ([IO.File]::ReadAllBytes($path)[4MB] -ne 66) { throw 'Independent readback failed' }
        Write-Output "PASS native in-page fault on $role"
    }
} finally {
    if (Test-Path -LiteralPath $image) {
        if ((Get-DiskImage -ImagePath $image).Attached) {
            $null = Dismount-DiskImage -ImagePath $image
        }
        Remove-Item -LiteralPath $image
    }
    [IO.Directory]::Delete($mount)
    Remove-Item -LiteralPath $commands
    [IO.Directory]::Delete($fixture)
}
