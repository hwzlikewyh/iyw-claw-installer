param([Parameter(Mandatory)] $Release, [Parameter(Mandatory)][string] $OutputDirectory)
$ErrorActionPreference = 'Stop'
$tag = $Release.tag_name
if ($Release.draft -or !$Release.prerelease -or $Release.target_commitish -cnotmatch '^[a-f0-9]{40}$' -or
    $tag -cnotmatch '^test-(\d+\.\d+\.\d+)-gpui-([a-f0-9]{12})$') { throw 'Expected a published GPUI test version' }
$version = $Matches[1]
if ($Matches[2] -cne $Release.target_commitish.Substring(0, 12)) { throw 'Mismatched GPUI source' }
$name = "iyw-claw_${version}_x64-app-payload.zip"

function PublishedAsset([string] $FileName, [long] $Limit) {
    $items = @($Release.assets | Where-Object name -CEQ $FileName)
    $asset = $items[0]
    if ($items.Count -ne 1 -or $asset.state -cne 'uploaded' -or $asset.id -notmatch '^[1-9][0-9]*$' -or
        $asset.browser_download_url -cne "https://github.com/hwzlikewyh/iyw-claw/releases/download/$tag/$FileName" -or
        $asset.size -notmatch '^[1-9][0-9]*$' -or [long]$asset.size -gt $Limit -or
        $asset.digest -cnotmatch '^sha256:[a-f0-9]{64}$') { throw "Invalid GPUI asset $FileName" }
    return $asset
}

$package = PublishedAsset $name 1GB
$signature = PublishedAsset "$name.sig" 32KB
New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
$file = Join-Path $OutputDirectory "$name.sig"
gh api "repos/hwzlikewyh/iyw-claw/releases/assets/$($signature.id)" -H 'Accept: application/octet-stream' > $file
if ($LASTEXITCODE -or (Get-Item -LiteralPath $file).Length -ne $signature.size -or
    "sha256:$((Get-FileHash -LiteralPath $file).Hash)" -ne $signature.digest) { throw 'GPUI signature download mismatch' }
$text = [IO.File]::ReadAllText((Resolve-Path -LiteralPath $file).Path).Trim()
if ($text -cnotmatch '^[A-Za-z0-9+/]+={0,2}$') { throw 'Expected a Base64 release signature' }
$header = @(
    "static_assert(std::string_view(IYW_GPUI_VERSION) == `"$version`");"
    "static_assert(std::string_view(IYW_GPUI_SOURCE) == `"$($Release.target_commitish)`");"
    "constexpr std::uint64_t PinnedSize = $($package.size);"
    "constexpr char PinnedDigest[] = `"$($package.digest.Substring(7))`";"
    "constexpr char PinnedSignature[] = `"$text`";"
)
Set-Content -LiteralPath (Join-Path $OutputDirectory 'gpui-payload.generated.h') -Value $header -Encoding ascii
