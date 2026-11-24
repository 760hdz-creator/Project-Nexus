# Project Nexus: exclude the install folder from Microsoft Defender (installer option, run elevated). Defender's
# machine-learning scan can flag the unsigned programs a game build makes. Uninstalling removes the exclusion.
param([Parameter(Mandatory = $true)][string]$ExcludeDir)
Add-MpPreference -ExclusionPath $ExcludeDir
