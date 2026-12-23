# Prepares UDK for editing a Global Agenda map: copies the packages the map needs from
# your own game into UDK and patches the copies. Game files are only read.
param([string]$Game, [string]$Udk)
$ErrorActionPreference = 'Stop'

function Ask-Folder($path, $text, $check) {
    while ($true) {
        if (-not $path) { $path = Read-Host $text }
        $path = $path.Trim().Trim('"')
        if ($path -and (Test-Path -LiteralPath (Join-Path $path $check))) { return $path }
        Write-Host "  '$path' is not the right folder (no $check inside)."
        $path = ''
    }
}

try {
    $Game = Ask-Folder $Game 'Global Agenda folder (contains "tggame")' 'tggame/CookedPC'
    $Udk = Ask-Folder $Udk 'UDK folder (contains "UDKGame")' 'UDKGame/Content'
    $cooked = Join-Path $Game 'tggame/CookedPC'
    $content = Join-Path (Join-Path $Udk 'UDKGame') 'Content'
    $packages = Join-Path $content 'GlobalAgenda'
    $maps = Join-Path $content 'Maps/GlobalAgenda'
    New-Item -ItemType Directory -Force $packages, $maps | Out-Null

    Write-Host 'Looking for the game packages...'
    $found = @{}
    Get-ChildItem -LiteralPath $cooked -Recurse -File -Filter *.upk | ForEach-Object { $found[$_.Name.ToLower()] = $_.FullName }

    $copied = 0; $kept = 0; $missing = @()
    foreach ($line in Get-Content -LiteralPath (Join-Path $PSScriptRoot 'packages.txt')) {
        $rel = $line.Trim()
        if (-not $rel) { continue }
        $name = ($rel -split '/')[-1]
        $target = Join-Path $packages $name
        if (Test-Path -LiteralPath $target) { $kept++; continue }
        $source = Join-Path $cooked $rel
        if (-not (Test-Path -LiteralPath $source)) { $source = $found[$name.ToLower()] }
        if (-not $source) { $missing += $name; continue }

        $d = [IO.File]::ReadAllBytes($source)
        if ($d.Length -lt 64 -or [BitConverter]::ToUInt32($d, 0) -ne 2653586369) { throw "$source is not a game package" }
        $d[6] = 0; $d[7] = 0                       # licensee version
        $n = [BitConverter]::ToInt32($d, 12)       # folder name length; negative means UTF-16
        if ($n -lt 0) { $n = -2 * $n }
        $d[16 + $n] = $d[16 + $n] -band 0xF7       # "cooked" flag
        [IO.File]::WriteAllBytes("$target.tmp", $d)
        Move-Item -LiteralPath "$target.tmp" -Destination $target
        $copied++
    }
    Write-Host "$copied packages copied, $kept already there."

    foreach ($map in Get-ChildItem -LiteralPath $PSScriptRoot -Filter *.udk) {
        $target = Join-Path $maps $map.Name
        if (Test-Path -LiteralPath $target) { Write-Host "Kept your existing $target (rename it first if you want the downloaded copy)" }
        else { Copy-Item -LiteralPath $map.FullName -Destination $target; Write-Host "Map: $target" }
    }
    if ($missing) { Write-Host "NOT FOUND in your game: $($missing -join ', ')"; exit 1 }
    Write-Host 'Done. Start UDK with: Binaries\Win64\UDK.exe editor'
} catch {
    Write-Host "FAILED: $_"
    exit 1
}
