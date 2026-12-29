R"ps($ErrorActionPreference = 'Stop'
if ($ExecutionContext.SessionState.LanguageMode -ne 'FullLanguage') { exit 24 }
[Console]::OutputEncoding = [Text.Encoding]::UTF8
$env:PSModulePath = [IO.Path]::Combine($PSHOME, 'Modules')
$request = $env:IYW_INSTALLER_IDENTITY_REQUEST | ConvertFrom-Json
$AppDirectory = $request.app
$StateFile = $request.state
$Restore = $request.restore
$allowedNames = @('IywAssistant.Desktop', 'IywAssistant.ShareTarget')
$publisherId = 'yvw4kk77tj4e6'
$locks = [Collections.Generic.List[IO.FileStream]]::new()

function Read-PackageManifest($Stream) {
    Add-Type -AssemblyName System.IO.Compression
    $zip = [IO.Compression.ZipArchive]::new($Stream, [IO.Compression.ZipArchiveMode]::Read, $true)
    try {
        $entry = $zip.GetEntry('AppxManifest.xml')
        if (!$entry -or $entry.Length -gt 1MB) { throw '分享身份清单无效。' }
        $script:resourceNames = @($zip.Entries | ForEach-Object { $_.FullName } | Where-Object {
            $_ -match '^(resources(?:\.scale-[0-9]+)?\.pri|Assets/[A-Z0-9_.-]+\.png)$'
        })
        $inputStream = $entry.Open()
        try {
            $settings = [Xml.XmlReaderSettings]::new()
            $settings.DtdProcessing = [Xml.DtdProcessing]::Prohibit
            $settings.MaxCharactersInDocument = 1MB
            $reader = [Xml.XmlReader]::Create($inputStream, $settings)
            try { $xml = [xml]::new(); $xml.Load($reader); return $xml }
            finally { $reader.Dispose() }
        } finally { $inputStream.Dispose() }
    } finally { $zip.Dispose() }
}

function Initialize-Identity([string]$Directory) {
    $script:app = [IO.Path]::GetFullPath($Directory)
    $script:share = Join-Path $app 'native-share'
    $script:packagePath = Join-Path $share 'IywAssistant.ShareTarget.msix'
    $msix = [IO.File]::Open($packagePath, 'Open', 'Read', 'Read')
    $locks.Add($msix)
    $signature = Get-AuthenticodeSignature -LiteralPath $packagePath
    if ($signature.Status -ne 'Valid' -or $signature.SignerCertificate.GetNameInfo('SimpleName', $false) -ne '厦门市虹约产品设计有限公司') { throw '分享身份包发布者签名校验失败。' }
    $script:publisher = $signature.SignerCertificate.Subject
    $manifest = Read-PackageManifest $msix
    $identity = $manifest.Package.Identity
    $script:packageName = $identity.Name
    if ($packageName -notin $allowedNames -or $identity.Publisher -ne $publisher) { throw '分享身份清单与发布者不匹配。' }
    $script:packageVersion = [version]$identity.Version
    $main = $packageName -eq 'IywAssistant.Desktop'
    $script:externalLocation = if ($main) { $app } else { $share }
    $script:receiver = if ($main) { 'iyw-claw.exe' } else { 'iyw-share-target.exe' }
    $script:applicationId = if ($main) { 'Share.Hub' } else { 'Share' }
    $application = @($manifest.Package.Applications.Application)
    if ($application.Count -ne 1 -or $application[0].Executable -ne $receiver -or $application[0].Id -ne $applicationId) { throw '分享清单的应用入口无效。' }
    $executable = Join-Path $externalLocation $receiver
    $locks.Add([IO.File]::Open($executable, 'Open', 'Read', 'Read'))
    $mainSignature = Get-AuthenticodeSignature -LiteralPath $executable
    if ($mainSignature.Status -ne 'Valid' -or $mainSignature.SignerCertificate.Subject -ne $publisher) {
        throw '主程序签名无效或与身份包发布者不匹配。'
    }
}
function Get-IdentityPackages {
    $packages = @(Get-AppxPackage -Name $packageName | Where-Object { $_.Name -eq $packageName })
    if ($packageName -notin $allowedNames -or ($packages | Where-Object { $_.Publisher -ne $publisher -or $_.PackageFamilyName -ne "${packageName}_$publisherId" })) { throw '分享包系列或发布者不匹配，已保留原记录。' }
    return $packages
}
function Get-ExternalLocation($Package) {
    $null = [Windows.Management.Deployment.PackageManager, Windows.Management.Deployment, ContentType=WindowsRuntime]
    $manager = New-Object Windows.Management.Deployment.PackageManager
    $native = $manager.FindPackageForUser('', $Package.PackageFullName)
    if (!$native) { throw '无法读取原身份包的安装位置。' }
    return [IO.Path]::GetFullPath($native.EffectiveLocation.Path)
}
function Save-IdentityState {
    if (Test-Path -LiteralPath $StateFile) { return }
    $original = @()
    foreach ($package in Get-IdentityPackages) {
        $location = ''
        try { $location = Get-ExternalLocation $package }
        catch { [Console]::Error.WriteLine("原身份位置读取失败：$($_.Exception.Message)") }
        $original += @{ Location = $location; FullName = $package.PackageFullName }
    }
    $state = @{ Name = $packageName; Publisher = $publisher; Original = $original }
    $temporary = $StateFile + '.new'
    [IO.File]::WriteAllText($temporary, ($state | ConvertTo-Json -Depth 4), [Text.Encoding]::UTF8)
    [IO.File]::Move($temporary, $StateFile)
}
function Test-Location($Package, $Directory) {
    return [string]::Equals((Get-ExternalLocation $Package).TrimEnd('\'), $Directory.TrimEnd('\'), [StringComparison]::OrdinalIgnoreCase)
}
function Remove-LegacyShare {
    if ($packageName -ne 'IywAssistant.Desktop') { return }
    foreach ($old in @(Get-AppxPackage -Name 'IywAssistant.ShareTarget')) {
        if ($old.PackageFamilyName -eq "IywAssistant.ShareTarget_$publisherId" -and $old.Publisher -eq $publisher -and
            ((Test-Location $old $app) -or (Test-Location $old $share))) {
            Remove-AppxPackage -Package $old.PackageFullName
        }
    }
}
function Assert-RegisteredIdentity {
    $packages = @(Get-IdentityPackages)
    if ($packages.Count -ne 1) { throw '注册后未取得唯一的当前用户身份记录。' }
    $package = $packages[0]
    if ($package.Version -ne $packageVersion -or $package.Status -ne 'Ok') {
        throw "注册后身份版本或状态不正确：$($package.Version) / $($package.Status)"
    }
    if (!(Test-Location $package $externalLocation)) {
        throw '注册后身份仍指向其他安装目录。'
    }
    $registered = (Get-AppxPackageManifest -Package $package.PackageFullName).Package.Applications.Application
    if (@($registered).Count -ne 1 -or $registered.Id -ne $applicationId -or $registered.Executable -ne $receiver) {
        throw 'Windows 已登记的应用入口与签名清单不匹配。'
    }
    if ($packageName -eq 'IywAssistant.Desktop') {
        if ('resources.pri' -notin $resourceNames -or 'Assets/Square44x44Logo.png' -notin $resourceNames -or
            'Assets/Square150x150Logo.png' -notin $resourceNames) { throw '签名身份包缺少必要的分享资源。' }
        foreach ($name in $resourceNames) {
            $expected = (Get-FileHash -LiteralPath (Join-Path $package.InstallLocation $name) -Algorithm SHA256).Hash
            if ($expected -ne (Get-FileHash -LiteralPath (Join-Path $app $name) -Algorithm SHA256).Hash) {
                throw "已注册的分享资源与应用不匹配：$name"
            }
        }
    }
}
function Test-PackageInUse($Failure) {
    for ($cause = $Failure.Exception; $cause; $cause = $cause.InnerException) {
        if ($cause.HResult -eq [int]0x80073D02 -or $cause.Message -match '\b0x80073D02\b') { return $true }
    }
    return $Failure.ErrorDetails.Message -match '\b0x80073D02\b'
}
function Add-Identity {
    $retryDelays = @(1, 2)
    for ($attempt = 0; ; $attempt++) {
        try {
            Add-AppxPackage -Path $packagePath -ExternalLocation $externalLocation -ForceUpdateFromAnyVersion
            break
        } catch {
            if (!(Test-PackageInUse $_)) { throw }
            if ($attempt -ge $retryDelays.Count) {
                throw "Windows 应用包仍被占用（0x80073D02）。请关闭原助理及其分享窗口后重试。$($_.Exception.Message)"
            }
            Start-Sleep -Seconds $retryDelays[$attempt]
        }
    }
    Assert-RegisteredIdentity
}
function Repair-Identity {
    try { Assert-RegisteredIdentity; return }
    catch { [Console]::Out.WriteLine("现有身份需要修复：$($_.Exception.Message)") }
    try {
        Add-Identity
        [Console]::Out.WriteLine('Windows 分享身份、应用入口和资源校验通过。')
        return
    } catch {
        if (Test-PackageInUse $_) { throw }
        [Console]::Error.WriteLine("正常注册失败，准备重建当前用户身份：$($_ | Out-String)")
    }
    $registered = @(Get-IdentityPackages)
    foreach ($package in $registered) {
        if (!(Test-Location $package $externalLocation)) { throw '其他安装位置的分享身份已保留。' }
    }
    foreach ($package in $registered) { Remove-AppxPackage -Package $package.PackageFullName }
    Add-Identity
    [Console]::Out.WriteLine('已重建当前用户分享身份并校验应用入口。')
}
function Restore-Identity {
    if (!(Test-Path -LiteralPath $StateFile)) { return }
    $state = Get-Content -LiteralPath $StateFile -Raw -Encoding UTF8 | ConvertFrom-Json
    $script:packageName = $state.Name
    $script:publisher = $state.Publisher
    if ($packageName -notin $allowedNames -or !$publisher) { throw '身份备份记录无效。' }
    if (@($state.Original).Count -eq 0) {
        foreach ($package in Get-IdentityPackages) {
            if ((Test-Location $package $AppDirectory) -or (Test-Location $package (Join-Path $AppDirectory 'native-share'))) { Remove-AppxPackage -Package $package.PackageFullName }
        }
        [Console]::Out.WriteLine('已移除本次未完成安装创建的身份记录。')
        return
    }
    if (@($state.Original).Count -ne 1 -or !$state.Original[0].Location) {
        throw '原身份位置无法确定，已保留诊断记录，重新安装时将修复身份。'
    }
    $originalLocation = [IO.Path]::GetFullPath($state.Original[0].Location).TrimEnd('\')
    if ([string]::Equals($originalLocation, [IO.Path]::GetFullPath($AppDirectory).TrimEnd('\'), [StringComparison]::OrdinalIgnoreCase) -and
        !(Test-Path -LiteralPath (Join-Path $originalLocation 'iyw-claw.exe') -PathType Leaf)) {
        foreach ($package in Get-IdentityPackages) {
            if (Test-Location $package $originalLocation) { Remove-AppxPackage -Package $package.PackageFullName }
        }
        [Console]::Out.WriteLine('原安装缺少主程序，已清理该残留安装的身份记录。')
        return
    }
    if ($packageName -eq 'IywAssistant.ShareTarget' -and [IO.Path]::GetFileName($originalLocation) -eq 'native-share') {
        $originalLocation = [IO.Path]::GetDirectoryName($originalLocation)
    }
    Initialize-Identity $originalLocation
    if ($packageName -ne $state.Name -or $publisher -ne $state.Publisher) { throw '原目录中的应用身份与备份不匹配。' }
    Repair-Identity
}
try {
    if ([Environment]::OSVersion.Version.Build -lt 19041) { exit 23 }
    if ($Restore) { Restore-Identity }
    else {
        Initialize-Identity $AppDirectory
        Save-IdentityState
        Repair-Identity
        Remove-LegacyShare
    }
    exit 0
} catch {
    [Console]::Error.WriteLine(($_ | Out-String))
    exit 1
} finally {
    foreach ($lock in $locks) { $lock.Dispose() }
}
)ps"
