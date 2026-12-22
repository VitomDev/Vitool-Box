# Writes catalog.json: every Vitool Box app (repositories of VitomDev with the
# vitool-box topic) with its manifest, releases and README, plus the hub's own
# latest release. Vitool Box reads this file from raw.githubusercontent.com,
# which has no API rate limit. Run it after publishing a release.
#   .\scripts\update-catalog.ps1            writes catalog.json
#   .\scripts\update-catalog.ps1 -Publish   also commits and pushes it
#   .\scripts\update-catalog.ps1 -Force     accepts fewer apps than the current one
# Needs the GitHub CLI (gh), signed in.
#
# Every Vitool Box reads the result, so anything unexpected (a GitHub error, a
# search that came back incomplete, a manifest with a wrong field) stops the
# script and leaves catalog.json as it was.

param([switch]$Publish, [switch]$Force)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$owner = 'VitomDev'
$hubRepo = 'Vitool-Box'

# Windows PowerShell re-encodes what native programs print, so gh writes to a
# file through cmd and the UTF-8 is read back untouched.
$scratch = [IO.Path]::GetTempFileName()
$scratchErrors = [IO.Path]::GetTempFileName()
trap { Remove-Item $scratch, $scratchErrors -ErrorAction SilentlyContinue; break }
# -Optional: the answer may be "not found", and then this returns nothing. Any
# other error (rate limit, network, GitHub down) says nothing about the app.
function Get-GitHub([string]$path, [string]$accept = 'application/vnd.github+json', [switch]$Optional) {
    cmd /c "gh api -H `"Accept: $accept`" `"$path`" > `"$scratch`" 2> `"$scratchErrors`""
    if ($LASTEXITCODE -ne 0) {
        $message = [IO.File]::ReadAllText($scratchErrors, [Text.Encoding]::UTF8).Trim()
        if ($Optional -and $message -match '\(HTTP 404\)') { return $null }
        throw "GitHub request failed ($path): $message"
    }
    return [IO.File]::ReadAllText($scratch, [Text.Encoding]::UTF8)
}

# The same checks as the hub (isApp in src/ui/app.js), which would leave the
# app out: better to hear about it here.
function Assert-Entry($entry) {
    $name = $entry.repo.name
    $manifest = $entry.manifest
    function Fail([string]$what) { throw "${name}: $what" }
    function Assert-Text($value, [string]$what, [switch]$Required) {
        if ($null -eq $value) { if ($Required) { Fail "$what is missing" } else { return } }
        # PowerShell 7 reads dates as DateTime.
        if ($value -isnot [string] -and $value -isnot [datetime]) { Fail "$what is not text" }
        if ($Required -and -not "$value") { Fail "$what is empty" }
    }
    function Assert-TextList($value, [string]$what) {
        if ($null -eq $value) { return }
        if ($value -isnot [array]) { Fail "$what is not a list" }
        foreach ($item in $value) { if ($item -isnot [string]) { Fail "$what has something that is not text" } }
    }

    foreach ($field in 'name', 'default_branch', 'html_url') { Assert-Text $entry.repo[$field] "repo.$field" -Required }
    foreach ($field in 'description', 'created_at') { Assert-Text $entry.repo[$field] "repo.$field" }
    if ($manifest -isnot [pscustomobject]) { Fail 'vitool.json is not an object' }
    Assert-Text $manifest.appId 'vitool.json: appId' -Required
    if ($manifest.appId -notmatch '^\{[0-9A-Fa-f]{8}(-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12}\}$') { Fail 'vitool.json: appId is not a {GUID}' }
    foreach ($field in 'name', 'tagline', 'category', 'icon', 'installer', 'exe') { Assert-Text $manifest.$field "vitool.json: $field" }
    foreach ($field in 'screenshots', 'settings') { Assert-TextList $manifest.$field "vitool.json: $field" }
    if ($null -ne $manifest.admin -and $manifest.admin -isnot [bool]) { Fail 'vitool.json: admin is not true or false' }
    foreach ($release in $entry.releases) { Assert-Release $release $name }
    Assert-Text $entry.readmeHtml 'the README'
}

function Assert-Release($release, [string]$name) {
    if ($release.tag_name -isnot [string] -or -not $release.tag_name) { throw "${name}: a release has no tag" }
    foreach ($field in 'html_url', 'body_html') {
        if ($null -ne $release[$field] -and $release[$field] -isnot [string]) { throw "$name $($release.tag_name): $field is not text" }
    }
    foreach ($asset in $release.assets) {
        if ($asset.name -isnot [string] -or $asset.browser_download_url -isnot [string] -or
            ($null -ne $asset.digest -and $asset.digest -isnot [string]) -or ($asset.size -isnot [int] -and $asset.size -isnot [long])) {
            throw "$name $($release.tag_name): the asset '$($asset.name)' is not valid"
        }
    }
}

function Release($release) {
    [ordered]@{
        tag_name     = $release.tag_name
        published_at = $release.published_at
        html_url     = $release.html_url
        body_html    = $release.body_html
        assets       = @($release.assets | ForEach-Object {
            [ordered]@{ name = $_.name; browser_download_url = $_.browser_download_url; digest = $_.digest; size = $_.size }
        })
    }
}

$search = Get-GitHub "search/repositories?q=topic:vitool-box+user:$owner&per_page=100" | ConvertFrom-Json
if ($search.incomplete_results -isnot [bool] -or $search.incomplete_results) {
    throw 'GitHub returned an incomplete list of repositories. Try again in a few minutes.'
}
$apps = @()
foreach ($repo in $search.items | Sort-Object name) {
    $manifestText = Get-GitHub "repos/$owner/$($repo.name)/contents/vitool.json" 'application/vnd.github.raw' -Optional
    if (-not $manifestText) { Write-Host "  $($repo.name): no vitool.json, skipped"; continue }
    $releases = @((Get-GitHub "repos/$owner/$($repo.name)/releases?per_page=20" 'application/vnd.github.html+json' | ConvertFrom-Json) |
        Where-Object { -not $_.draft -and -not $_.prerelease })
    if (-not $releases) { Write-Host "  $($repo.name): no release, skipped"; continue }
    $entry = [ordered]@{
        repo       = [ordered]@{
            name = $repo.name; default_branch = $repo.default_branch; description = $repo.description
            html_url = $repo.html_url; created_at = $repo.created_at
        }
        manifest   = $manifestText | ConvertFrom-Json
        releases   = @($releases | ForEach-Object { Release $_ })
        readmeHtml = Get-GitHub "repos/$owner/$($repo.name)/readme" 'application/vnd.github.html' -Optional
    }
    Assert-Entry $entry
    $apps += $entry
    Write-Host "  $($repo.name) $($releases[0].tag_name)"
}

# With body_html: the hub shows these notes once after updating itself.
$hubText = Get-GitHub "repos/$owner/$hubRepo/releases/latest" 'application/vnd.github.html+json' -Optional
$hub = if ($hubText) { Release ($hubText | ConvertFrom-Json) } else { $null }
if ($hub) { Assert-Release $hub $hubRepo }

$file = Join-Path $root 'catalog.json'
if (-not $apps.Count) { throw 'No apps found: catalog.json was not changed.' }
if ((Test-Path $file) -and -not $Force) {
    $current = [IO.File]::ReadAllText($file, [Text.Encoding]::UTF8) | ConvertFrom-Json
    $names = @($apps | ForEach-Object { $_.repo.name })
    $missing = @($current.apps | ForEach-Object { $_.repo.name } | Where-Object { $names -notcontains $_ })
    if ($apps.Count -lt @($current.apps).Count) {
        throw "Only $($apps.Count) apps found and catalog.json has $(@($current.apps).Count) (missing: $($missing -join ', ')). It was not changed: use -Force if this is right."
    }
    if ($missing) { Write-Warning "No longer in the catalog: $($missing -join ', ')" }
}
$catalog = [ordered]@{
    version   = 1
    generated = (Get-Date).ToUniversalTime().ToString('yyyy-MM-ddTHH:mm:ssZ')
    apps      = $apps
    hub       = $hub
}
[IO.File]::WriteAllText($file, ($catalog | ConvertTo-Json -Depth 20 -Compress), [Text.UTF8Encoding]::new($false))
Remove-Item $scratch, $scratchErrors
Write-Host "catalog.json: $($apps.Count) apps"

if ($Publish) {
    # git prints its progress on stderr ("To https://github.com/..."). When this
    # script's output is redirected, Windows PowerShell turns those lines into
    # errors and 'Stop' would end the script before the website rebuild. Only
    # git's exit code decides whether it failed.
    function Invoke-Git {
        $ErrorActionPreference = 'Continue'
        & git -C $root @args 2>&1 | ForEach-Object { "$_" }
        if ($LASTEXITCODE -ne 0) { throw "git $($args[0]) failed with exit code $LASTEXITCODE" }
    }

    Invoke-Git add catalog.json
    git -C $root diff --cached --quiet -- catalog.json
    if ($LASTEXITCODE -eq 0) { Write-Host 'catalog.json is unchanged'; return }
    Invoke-Git commit -m 'Update catalog' -- catalog.json
    Invoke-Git push
    # The push starts .github/workflows/deploy-web.yml, which rebuilds the
    # website (vitoolbox.vitom.dev) so it shows the new versions.
    Write-Host 'The website will be rebuilt by GitHub Actions in about 2 minutes'
}
