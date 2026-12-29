# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
#
# UNPROVEN sketch: build/package mcplive for Windows via KDE Craft.
# Never executed. See README.md in this directory for bring-up checks
# (console subsystem / stdio is the big one).
param(
    [string]$CraftRoot = "$env:USERPROFILE\CraftRoot",
    [string]$SourceDir = (Resolve-Path "$PSScriptRoot\..\..")
)
$ErrorActionPreference = "Stop"

# 1. Craft must already be installed and configured for a Windows target
#    (see .craft.ini: windows-msvc2026_64-cl or windows-mingw_64-gcc).
if (-not (Test-Path "$CraftRoot\craft\craftenv.ps1")) {
    throw "Craft not found at $CraftRoot - install KDE Craft first (upstream docs)."
}
& "$CraftRoot\craft\craftenv.ps1"

# 2. Point the kdenlive blueprint at this fork checkout.
#    Craft override mechanism: craft --options / blueprint config.
#    BUILD_MCP defaults ON in CMakeLists.txt; nothing to pass.
craft --options "kde/kdemultimedia/kdenlive.srcDir=$SourceDir" kdenlive

# 3. Package (NSIS installer and/or AppX per .craft.ini blueprint settings).
craft --package kdenlive

Write-Host "Done (if this ever runs): smoke-test kdenlive.exe --mcp from a terminal."
