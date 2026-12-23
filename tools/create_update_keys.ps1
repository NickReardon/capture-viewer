<#
.SYNOPSIS
Creates the two keys that sign updates (issue #82). The owner runs this, in their own terminal, once.

.DESCRIPTION
1. Creates the release-signing environment on GitHub: only main may use it, and you approve every use.
2. Creates the main key and stores it there as a secret. It is never shown or written to disk.
3. Creates the spare key and puts it on the clipboard for your password manager, then checks the saved copy.
4. Prints the two public keys, which are safe to share. They go into src/update_keys.h.

Needs the GitHub CLI, signed in as the owner. Close other clipboard managers first.

.EXAMPLE
.\tools\create_update_keys.ps1
#>
param(
    [string]$Repository = 'NickReardon/capture-viewer',
    [switch]$Replace # Replaces a main key that is already stored.
)

$ErrorActionPreference = 'Stop'
$environmentName = 'release-signing'
$secretName = 'UPDATE_SIGNING_KEY'

function Assert-GitHub([string]$Action) {
    if ($LASTEXITCODE -ne 0) {
        throw "$Action failed. No key was stored."
    }
}

# ECDSA P-256. PrivateText is PKCS #8 PEM, PublicHex is x then y.
function New-UpdateKey {
    $parameters = New-Object System.Security.Cryptography.CngKeyCreationParameters
    $parameters.ExportPolicy = [System.Security.Cryptography.CngExportPolicies]::AllowPlaintextExport
    # Without a name, Windows keeps the key in memory only. PowerShell turns $null into an empty name here, which
    # would store the key on this PC.
    $key = [System.Security.Cryptography.CngKey]::Create(
        [System.Security.Cryptography.CngAlgorithm]::ECDsaP256, [NullString]::Value, $parameters)
    try {
        if (-not $key.IsEphemeral) {
            $key.Delete()
            throw 'Windows stored the key on this PC instead of keeping it in memory. It was deleted again.'
        }
        $private = $key.Export([System.Security.Cryptography.CngKeyBlobFormat]::Pkcs8PrivateBlob)
        # An 8 byte header, then x and y.
        $public = $key.Export([System.Security.Cryptography.CngKeyBlobFormat]::EccPublicBlob)
        $body = [Convert]::ToBase64String($private, 'InsertLineBreaks').Replace("`r", '')
        [pscustomobject]@{
            PrivateText = "-----BEGIN PRIVATE KEY-----`n$body`n-----END PRIVATE KEY-----"
            PublicHex   = [BitConverter]::ToString($public, 8, 64).Replace('-', '').ToLower()
        }
    }
    finally {
        $key.Dispose()
    }
}

# Kept out of the clipboard history (Win+V) and out of the clipboard sync between devices.
function Set-PrivateClipboard([string]$Text) {
    Add-Type -AssemblyName System.Windows.Forms
    $data = New-Object System.Windows.Forms.DataObject
    $data.SetData([System.Windows.Forms.DataFormats]::UnicodeText, $Text)
    foreach ($format in 'ExcludeClipboardContentFromMonitorProcessing', 'CanIncludeInClipboardHistory', 'CanUploadToCloudClipboard') {
        $data.SetData($format, (New-Object System.IO.MemoryStream (, [byte[]](0, 0, 0, 0))))
    }
    [System.Windows.Forms.Clipboard]::SetDataObject($data, $true)
}

# Password managers may join the lines, which does no harm.
function Get-KeyBody([string]$Text) {
    ($Text -replace '-----(BEGIN|END) PRIVATE KEY-----', '') -replace '\s', ''
}

$user = gh api user | ConvertFrom-Json
Assert-GitHub 'Reading your GitHub account'
if ($user.login -ne $Repository.Split('/')[0]) {
    throw "The GitHub CLI is signed in as $($user.login), which does not own $Repository. No key was stored."
}

# The rules come first, so the key is never stored without them.
$rules = @{
    prevent_self_review      = $false # You push the tag and approve the signing.
    reviewers                = @(@{ type = 'User'; id = $user.id })
    deployment_branch_policy = @{ protected_branches = $false; custom_branch_policies = $true }
} | ConvertTo-Json -Depth 4
$rules | gh api -X PUT "repos/$Repository/environments/$environmentName" --input - | Out-Null
Assert-GitHub "Creating the $environmentName environment"

$policiesPath = "repos/$Repository/environments/$environmentName/deployment-branch-policies"
$policies = gh api $policiesPath | ConvertFrom-Json
Assert-GitHub 'Reading the allowed branches'
if (-not ($policies.branch_policies | Where-Object { $_.name -eq 'main' -and $_.type -eq 'branch' })) {
    gh api -X POST $policiesPath -f name=main -f type=branch | Out-Null
    Assert-GitHub 'Allowing main'
}

# The API cannot change this one setting.
$environment = gh api "repos/$Repository/environments/$environmentName" | ConvertFrom-Json
Assert-GitHub 'Reading the environment'
while ($environment.can_admins_bypass -ne $false) {
    Write-Host ''
    Write-Host 'One setting has to be changed by hand. The page opens in your browser:'
    Write-Host '  1. Untick "Allow administrators to bypass configured protection rules".'
    Write-Host '  2. Click "Save protection rules".'
    Start-Process "https://github.com/$Repository/settings/environments/$($environment.id)/edit"
    Read-Host 'Press Enter when it is saved' | Out-Null
    $environment = gh api "repos/$Repository/environments/$environmentName" | ConvertFrom-Json
    Assert-GitHub 'Reading the environment'
}

$policies = gh api $policiesPath | ConvertFrom-Json
Assert-GitHub 'Reading the allowed branches'
$reviewRule = $environment.protection_rules | Where-Object type -eq 'required_reviewers'
$allowed = @($policies.branch_policies | ForEach-Object { "$($_.type) $($_.name)" }) -join ', '
$reviewers = @($reviewRule.reviewers | ForEach-Object { $_.reviewer.login }) -join ', '
if ($allowed -ne 'branch main' -or $reviewers -ne $user.login) {
    throw "The environment allows '$allowed' with reviewers '$reviewers', expected only main and you. No key was stored."
}

$secrets = @(gh secret list --env $environmentName --repo $Repository --json name --jq '.[].name')
Assert-GitHub 'Listing the secrets'
if ($secrets -contains $secretName -and -not $Replace) {
    throw "$secretName is already stored. Installed apps trust it, so use -Replace only when it is lost or leaked."
}

# The spare first: if saving it goes wrong, nothing has been stored yet.
$spareKey = New-UpdateKey
try {
    Set-PrivateClipboard $spareKey.PrivateText
    Write-Host ''
    Write-Host 'The spare private key is on your clipboard. Save it in your password manager as'
    Write-Host '"Capture Viewer update signing, spare key". Do not paste it anywhere else.'
    Read-Host 'Press Enter when it is saved' | Out-Null
    do {
        [System.Windows.Forms.Clipboard]::Clear()
        Write-Host 'Now copy it back out of the password manager, to check the saved copy.'
        Read-Host 'Press Enter when it is copied' | Out-Null
        $isSaved = (Get-KeyBody ([System.Windows.Forms.Clipboard]::GetText())) -ceq (Get-KeyBody $spareKey.PrivateText)
        if (-not $isSaved) {
            Write-Host 'That is not the spare key. It is on your clipboard again, save it once more.'
            Set-PrivateClipboard $spareKey.PrivateText
            Read-Host 'Press Enter when it is saved' | Out-Null
        }
    } until ($isSaved)
}
finally {
    [System.Windows.Forms.Clipboard]::Clear()
    $spareKey.PrivateText = $null
}

$mainKey = New-UpdateKey
$mainKey.PrivateText | gh secret set $secretName --env $environmentName --repo $Repository
Assert-GitHub 'Storing the main key'
$mainKey.PrivateText = $null

Write-Host ''
Write-Host 'Done. These are the public keys. They are not secret, so paste both lines into the chat:'
Write-Host "main:  $($mainKey.PublicHex)"
Write-Host "spare: $($spareKey.PublicHex)"
