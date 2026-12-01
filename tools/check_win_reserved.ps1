# Falla si un fuente usa como identificador una palabra que un header de
# Windows redefine como macro. windef.h hace `#define near`, `#define far` y
# `#define small`, de modo que MSVC convierte
#
#     const QAudioFormat near = dev.nearestFormat(fmt);
#
# en `const QAudioFormat = ...` y suelta un C2513 ("no variable declared before
# '='") en una línea que a simple vista está bien. Linux NO lo ve: <windows.h>
# no está en el build por defecto, así que el árbol puede quedar rojo solo en
# Windows. Este guard lo agarra antes de compilar.
#
# Uso:  pwsh ./tools/check_win_reserved.ps1   (desde la raíz del repo)
$ErrorActionPreference = 'Stop'

$root = Split-Path -Parent $PSScriptRoot
$src = Join-Path $root 'src'
if (-not (Test-Path -LiteralPath $src)) {
    Write-Host "no encuentro $src (¿lo lanzas desde la raíz del repo?)"
    exit 1
}

$bad = New-Object System.Collections.Generic.List[string]
Get-ChildItem -LiteralPath $src -Recurse -File |
  Where-Object { $_.Extension -in '.cpp', '.h' } |
  ForEach-Object {
    $file = $_
    $n = 0
    foreach ($line in [System.IO.File]::ReadAllLines($file.FullName)) {
        $n++
        # una definición/undef de la macro es legítima; úsala como variable no.
        if ($line -match '^\s*#\s*(define|undef)\b') { continue }
        # un comentario no declara nada (y es justo donde se explica el guard).
        if ($line -match '^\s*(//|\*|/\*)') { continue }
        # declaración/uso como variable: `near = ...` o `near;`
        if ($line -match '\b(near|far|small)\s*=[^=]' -or $line -match '\b(near|far|small)\s*;') {
            $bad.Add(("{0}:{1}: {2}" -f $file.FullName, $n, $line.Trim()))
        }
    }
}

if ($bad.Count -gt 0) {
    Write-Host "Identificadores reservados de Windows usados como variable"
    Write-Host "(windef.h los redefine como macro: near / far / small):"
    foreach ($b in $bad) { Write-Host "  $b" }
    exit 1
}
Write-Host "guard OK: ningún fuente del árbol usa near/far/small como identificador"
