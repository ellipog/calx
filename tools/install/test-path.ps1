param([Parameter(Mandatory)][string]$Bin)
$ErrorActionPreference = 'Stop'

# Load only the installer's PATH calculation, without downloading or writing to the user profile.
$installer = Get-Command "$PSScriptRoot\install.ps1"
$function = $installer.ScriptBlock.Ast.Find({
    param($node)
    $node -is [Management.Automation.Language.FunctionDefinitionAst] -and $node.Name -eq 'Get-CalxUserPath'
}, $false)
. ([scriptblock]::Create($function.Extent.Text))

$Bin = (Get-Item $Bin).FullName
function Test-UserPath($before, $expected) {
    $after = Get-CalxUserPath $before $Bin
    if ($after -cne $expected) { throw "Expected '$expected', got '$after'" }
    if ((Get-CalxUserPath $after $Bin) -cne $after) { throw "Reinstall changed '$after'" }

    # Give a fresh process only the simulated user PATH, not the installer's session PATH.
    $env:Path = $after
    $found = & "$env:SystemRoot\System32\where.exe" '$PATH:calx.exe'
    if ($LASTEXITCODE -ne 0 -or $found -ne "$Bin\calx.exe") { throw "Cannot find calx in '$after'" }
}

$original = $env:Path
try {
    Test-UserPath $null $Bin
    Test-UserPath '' $Bin
    Test-UserPath 'C:\WindowsApps' "C:\WindowsApps;$Bin"
    Test-UserPath ';C:\WindowsApps;;' "C:\WindowsApps;$Bin"
    Test-UserPath 'C:\Tools;C:\WindowsApps' "C:\Tools;C:\WindowsApps;$Bin"
    Test-UserPath "C:\Tools;$Bin;C:\WindowsApps" "C:\Tools;$Bin;C:\WindowsApps"
} finally {
    $env:Path = $original
}
