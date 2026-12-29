# Installs Windhover into %LOCALAPPDATA%\Programs\Windhover (or $env:WINDHOVER_HOME). Run it again to update.
#   irm https://raw.githubusercontent.com/TurtolBwoah/Windhover/main/install.ps1 | iex

# A script block, so a half-downloaded script does nothing and no variables are left in your shell.
& {
    $ErrorActionPreference = 'Stop'
    $ProgressPreference = 'SilentlyContinue'  # Windows PowerShell downloads very slowly with the progress bar
    [Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12

    $api = if ($env:WINDHOVER_API) { $env:WINDHOVER_API } else { 'https://api.github.com/repos/TurtolBwoah/Windhover/releases?per_page=100' }
    $dir = if ($env:WINDHOVER_HOME) { $env:WINDHOVER_HOME } else { Join-Path $env:LOCALAPPDATA 'Programs\Windhover' }

    # Newest first. The repository also has releases that are not Windhover itself.
    $releases = Invoke-RestMethod $api
    $asset = @($releases.assets) | Where-Object { $_.name -match '^windhover-[\d.]+-windows-x64\.zip$' } | Select-Object -First 1
    if (-not $asset) { throw 'windhover install: no release has a Windows download yet' }

    $tmp = Join-Path ([IO.Path]::GetTempPath()) ([IO.Path]::GetRandomFileName())
    New-Item -ItemType Directory $tmp | Out-Null
    try {
        $zip = Join-Path $tmp $asset.name
        Write-Host "Downloading $($asset.name)"
        Invoke-WebRequest $asset.browser_download_url -OutFile $zip -UseBasicParsing
        Invoke-WebRequest "$($asset.browser_download_url).sha256" -OutFile "$zip.sha256" -UseBasicParsing
        $want = ((Get-Content "$zip.sha256" -Raw) -split '\s+')[0]
        if ((Get-FileHash $zip -Algorithm SHA256).Hash -ne $want) { throw 'windhover install: the download does not match its checksum' }
        Expand-Archive $zip $tmp
        New-Item -ItemType Directory $dir -Force | Out-Null
        Copy-Item (Join-Path $tmp ($asset.name -replace '\.zip$', '') | Join-Path -ChildPath '*') $dir -Recurse -Force
    } finally {
        Remove-Item $tmp -Recurse -Force
    }

    $bin = Join-Path $dir 'bin'
    $version = & (Join-Path $bin 'wind.exe') --version
    if ($LASTEXITCODE -ne 0) { throw "windhover install: wind was installed in $bin but does not run" }
    Write-Host "Installed $version in $bin"

    # Read the user PATH unexpanded, so entries like %USERPROFILE%\x stay as they are.
    $key = Get-Item 'HKCU:\Environment'
    $path = $key.GetValue('Path', '', 'DoNotExpandEnvironmentNames')
    if (($path -split ';') -notcontains $bin) {
        $new = (@($path.TrimEnd(';'), $bin) | Where-Object { $_ }) -join ';'
        Set-ItemProperty 'HKCU:\Environment' -Name Path -Value $new -Type ExpandString
        # Any change through this call tells running programs that the environment changed.
        [Environment]::SetEnvironmentVariable('WINDHOVER_PATH_CHANGED', $null, 'User')
    }
    if (($env:Path -split ';') -notcontains $bin) { $env:Path = "$env:Path;$bin" }
    Write-Host 'Run: wind doctor'
}
