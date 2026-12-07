param([Parameter(Mandatory)][string]$ToolchainBin, [string]$CharacterRom, [string]$Disk2Rom)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$tc = (Resolve-Path -LiteralPath $ToolchainBin).Path
$env:PATH = "$tc;$env:PATH"
& "$tc/vasmm68k_mot.exe" -m68060 -Fhunk -phxass -o "$root/cpu.o" "$root/cpu.s"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
$ndk = Join-Path (Split-Path $tc) 'm68k-amigaos/ndk-include'
& "$tc/vasmm68k_mot.exe" -m68060 -Fhunk -phxass "-I$ndk" -o "$root/aga-c2p.o" "$root/aga-c2p.s"
if ($LASTEXITCODE) { exit $LASTEXITCODE }
$extra = @()
$output = "$root/IIe060"
$generated = $null
try {
    $romDefinitions = @()
    if ($CharacterRom) {
        $bytes = [IO.File]::ReadAllBytes((Resolve-Path -LiteralPath $CharacterRom).Path)
        if ($bytes.Length -ne 4096) { throw 'The character ROM must be exactly 4096 bytes.' }
        $romDefinitions += "const unsigned char iie_character_rom[4096] = {$($bytes -join ',')};"
        $extra += '-DIIE_EMBEDDED_FONT'
    }
    if ($Disk2Rom) {
        $bytes = [IO.File]::ReadAllBytes((Resolve-Path -LiteralPath $Disk2Rom).Path)
        if ($bytes.Length -ne 256) { throw 'The Disk II ROM must be exactly 256 bytes.' }
        $romDefinitions += "const unsigned char iie_disk2_rom[256] = {$($bytes -join ',')};"
        $extra += '-DIIE_EMBEDDED_DISK2'
    }
    if ($romDefinitions.Count) {
        $generated = Join-Path ([IO.Path]::GetTempPath()) "iie060-$([guid]::NewGuid()).c"
        [IO.File]::WriteAllLines($generated, [string[]]$romDefinitions)
        $extra += $generated
        $output = "$root/IIe060-local"
    }
    & "$tc/m68k-amigaos-gcc.exe" -m68060 -msoft-float -mcrt=nix20 -O3 -std=gnu99 -Wall -Wextra "$root/amiga.c" "$root/launcher.c" "$root/machine.c" "$root/disk2.c" "$root/cpu.o" "$root/aga-c2p.o" @extra -o $output
    exit $LASTEXITCODE
} finally {
    if ($generated) { Remove-Item -LiteralPath $generated -ErrorAction SilentlyContinue }
}
