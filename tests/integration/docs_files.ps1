# Copyright (c) 2026 C. Klukas. All rights reserved.
# SPDX-License-Identifier: MIT
#
# What is different on Windows for ckdocs: names with backslashes between
# their directories, letter case that does not matter, junctions and drives,
# and the preview's sockets.
param(
    [Parameter(Mandatory=$true)][string]$Ckdocs,
    [Parameter(Mandatory=$true)][string]$TestRoot
)
$ErrorActionPreference = 'Stop'
$Ckdocs = (Resolve-Path -LiteralPath $Ckdocs).Path
$TestRoot = (Resolve-Path -LiteralPath $TestRoot).Path
$fixture = Join-Path $TestRoot ('ckdocs-files-' + [Guid]::NewGuid().ToString('N'))
$utf8 = New-Object System.Text.UTF8Encoding($false)
$oldTemp = $env:TEMP; $oldTmp = $env:TMP; $oldTmpdir = $env:TMPDIR
$script:serving = $null
$script:code = 0

function Assert([bool]$Condition, [string]$Message) {
    if (!$Condition) { throw $Message }
}
function Put([string]$Path, [string]$Content) {
    New-Item -ItemType Directory -Force -Path (Split-Path -Parent $Path) | Out-Null
    [IO.File]::WriteAllText($Path, $Content, $utf8)
}
# Runs ckdocs, sets $script:code and returns everything it said.
function Run([string[]]$Arguments) {
    $ErrorActionPreference = 'Continue'  # what a program writes to its error output is no error of this script
    $said = & $Ckdocs @Arguments 2>&1 | ForEach-Object { "$_" } | Out-String
    $script:code = $LASTEXITCODE
    return $said
}
function Build([string[]]$Arguments) {
    $said = Run (@('build') + $Arguments)
    Assert ($script:code -eq 0) ("build $Arguments failed: $said")
    return $said
}
function InRepository([string]$Directory, [string[]]$Arguments) {
    $ErrorActionPreference = 'Continue'
    $said = & git -C $Directory -c core.autocrlf=false -c user.name=Test -c user.email=test@example.invalid -c commit.gpgsign=false @Arguments 2>&1 |
        ForEach-Object { "$_" } | Out-String
    if ($LASTEXITCODE -ne 0) { throw "git $Arguments failed: $said" }
}
# The files below a directory, as a site names them.
function Listing([string]$Directory) {
    $prefix = (Resolve-Path -LiteralPath $Directory).ProviderPath.TrimEnd('\').Length + 1
    return @(Get-ChildItem -LiteralPath $Directory -Recurse -Force -File | ForEach-Object { $_.FullName.Substring($prefix).Replace('\', '/') } | Sort-Object)
}
function Connect([int]$Port) {
    $client = New-Object System.Net.Sockets.TcpClient('127.0.0.1', $Port)
    $client.GetStream().ReadTimeout = 15000
    return $client
}
function Send($Client, [string]$Text) {
    $bytes = $utf8.GetBytes($Text)
    $Client.GetStream().Write($bytes, 0, $bytes.Length)
}
# Reads until the text matches, or to the end when no pattern is given.
function Receive($Client, [string]$Pattern) {
    $buffer = New-Object byte[] 65536
    $text = ''
    while ($true) {
        $count = $Client.GetStream().Read($buffer, 0, $buffer.Length)
        if ($count -eq 0) { return $text }
        $text += $utf8.GetString($buffer, 0, $count)
        if ($Pattern -and $text -match $Pattern) { return $text }
    }
}
function Request([int]$Port, [string]$Line, [string]$HostName = 'localhost') {
    $client = Connect $Port
    try {
        Send $client "$Line HTTP/1.1`r`nHost: $HostName`r`n`r`n"
        return Receive $client ''
    } finally { $client.Close() }
}
function Log { return [string](Get-Content -LiteralPath (Join-Path $fixture 'serve.log') -Raw -ErrorAction SilentlyContinue) }
function Await([string]$What, [scriptblock]$Condition) {
    for ($attempt = 0; $attempt -lt 150; $attempt++) {
        if (& $Condition) { return }
        if ($script:serving -and $script:serving.HasExited) { throw "$What`: the preview ended: $(Get-Content -LiteralPath (Join-Path $fixture 'serve-error.log') -Raw)" }
        Start-Sleep -Milliseconds 100
    }
    throw "$What`: $(Log)"
}
function Stop-Serving {
    if (!$script:serving) { return }
    if (!$script:serving.HasExited) { $script:serving.Kill(); $script:serving.WaitForExit() }
    $script:serving.Dispose()
    $script:serving = $null
}

try {
    New-Item -ItemType Directory -Path (Join-Path $fixture 'tmp') | Out-Null
    $env:TEMP = Join-Path $fixture 'tmp'; $env:TMP = $env:TEMP; $env:TMPDIR = $env:TEMP

    # ---- directories, without a repository -----------------------------------
    $tree = Join-Path $fixture 'tree'
    Put "$tree\ckdocs.yml" "version: 1`r`nsite:`r`n  title: Files`r`nsource: docs`r`n"
    Put "$tree\docs\README.md" "# Home`r`n`r`n[Deep](guides/more/deep.md#part) ![P](guides/pic.png)`r`n"
    Put "$tree\docs\guides\more\deep.md" "# Deep`r`n`r`nPart`r`n----`r`n`r`n[Home](../../README.md)`r`n"
    Put "$tree\docs\guides\pic.png" 'png'
    $site = Join-Path $fixture 'site'
    Build @('--root', $tree, '--out', $site, '--strict') | Out-Null
    $files = Listing $site
    foreach ($name in 'index.html', 'guides/more/deep.html', 'guides/more/deep.html.md', 'guides/pic.png') {
        Assert ($files -ccontains $name) "$name is missing: $files"
    }
    Assert ([IO.File]::ReadAllText("$site\index.html").Contains('href="guides/more/deep.html#part"')) 'the link to a page in a directory is wrong'

    # ---- only its own files are replaced -------------------------------------
    $said = Run @('build', '--root', $tree, '--out', $site)
    Assert ($script:code -eq 1 -and $said.Contains('--clean')) "a site was replaced without --clean: $said"
    Put "$site\guides\more\mine.txt" 'mine'
    Put "$site\CNAME" 'docs.example.test'
    Put "$site\.git\config" 'config'
    [IO.File]::Move("$tree\docs\guides\more\deep.md", "$tree\docs\guides\more\Deep.md")
    Put "$tree\docs\README.md" "# Home`r`n`r`n[Deep](guides/more/Deep.md#part)`r`n"
    Build @('--root', $tree, '--out', $site, '--strict', '--clean') | Out-Null
    $files = Listing $site
    foreach ($name in 'guides/more/mine.txt', 'CNAME', '.git/config', 'guides/more/Deep.html') {
        Assert ($files -ccontains $name) "$name is gone: $files"
    }
    Assert (!($files -ccontains 'guides/pic.png') -and !($files -ccontains 'guides/more/deep.html')) "an old file is still there: $files"

    # A site of an older version, which kept no record of its files.
    $older = Join-Path $fixture 'older'
    $page = '<!doctype html><html><head><meta name="generator" content="ckdocs 1.1.6"></head><body></body></html>'
    Put "$older\.ckdocs" "version=1`ngenerator=ckdocs 1.1.6`npages=2`n"
    Put "$older\index.html" $page
    Put "$older\old\page.html" $page
    Put "$older\old\mine.txt" 'mine'
    # What a killed build of such a version left beside it.
    $left = $older + '.tmp-0123456789abcdef0123456789abcdef'
    Put "$left\old\page.html" $page
    (Get-Item -LiteralPath $left).LastWriteTime = (Get-Date).AddHours(-1)
    Build @('--root', $tree, '--out', $older, '--clean') | Out-Null
    $files = Listing $older
    Assert (!($files -ccontains 'old/page.html') -and ($files -ccontains 'old/mine.txt')) "a page of the older site is not known: $files"
    Assert (!(Test-Path -LiteralPath $left)) 'the directory of a killed build is still there'
    Assert (@(Get-ChildItem -LiteralPath $fixture -Force -Directory -Filter '*.tmp-*').Count -eq 0) 'a build left its own directory behind'

    # ---- two spellings of one file ---------------------------------------------
    # The old address of a page renamed in upper and lower case only is the page.
    $renamed = Join-Path $fixture 'renamed'
    Put "$renamed\ckdocs.yml" "version: 1`nsite:`n  title: Renamed`nredirects:`n  - from: Guide/SETUP.html`n    to: docs/guide/setup.md`n"
    Put "$renamed\docs\README.md" "# Home`n"
    Put "$renamed\docs\guide\setup.md" "---`nredirect_from: Setup.md`n---`n`n# Setup`n`nThe whole text.`n"
    $site = Join-Path $fixture 'renamed-site'
    $said = Build @('--root', $renamed, '--out', $site, '--strict')
    foreach ($name in 'setup.html', 'setup.html.md') {
        Assert ([IO.File]::ReadAllText("$site\guide\$name").Contains('The whole text.')) "a redirect was written over guide/$name`: $said"
    }
    Assert ($said.Contains("docs/guide/setup.md: no redirect is written at 'guide/Setup.html', which is the same file as '") -and $said.Contains("ckdocs.yml: no redirect is written at 'Guide/SETUP.html'")) "the build does not say what it left out: $said"
    # Two files of the site that this disk cannot hold beside each other.
    Put "$renamed\docs\README.md" "# Home`n`n[Old](Page.html)`n"
    Put "$renamed\docs\page.md" "# Page`n"
    Put "$renamed\docs\Page.html" '<p>Old</p>'
    $said = Run @('build', '--root', $renamed, '--out', $site, '--clean')
    Assert ($script:code -eq 1 -and $said.Contains("both 'page.html' and 'Page.html', which are one file on this disk")) "one file took the place of another: $said"
    Assert ([IO.File]::ReadAllText("$site\guide\setup.html").Contains('The whole text.')) 'a build that failed changed the site'

    # ---- junctions and drives --------------------------------------------------
    $target = Join-Path $fixture 'target'
    New-Item -ItemType Directory -Path $target | Out-Null
    $junction = Join-Path $fixture 'junction'
    New-Item -ItemType Junction -Path $junction -Target $target | Out-Null
    foreach ($round in 1, 2) { Build @('--root', $tree, '--out', $junction, '--clean') | Out-Null }
    Assert (Test-Path -LiteralPath "$target\index.html") 'the site is not where the junction leads'
    Assert (((Get-Item -LiteralPath $junction -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) -ne 0) 'the junction was replaced'
    [IO.Directory]::Delete($junction)

    $free = [char[]](68..90) | Where-Object { !(Test-Path -LiteralPath "$_`:\") -and !([IO.DriveInfo]::GetDrives().Name -contains "$_`:\") } | Select-Object -First 1
    if ($free) {
        $process = Start-Process -FilePath $Ckdocs -ArgumentList "build --root `"$tree`" --out $free`:\docs\site" -PassThru -NoNewWindow -RedirectStandardError "$fixture\drive.log" -RedirectStandardOutput "$fixture\drive-out.log"
        $null = $process.Handle  # without it, the exit code is not kept
        $ended = $process.WaitForExit(30000)
        if (!$ended) { $process.Kill(); $process.WaitForExit() }
        Assert $ended 'a drive that does not exist kept the build busy'
        Assert ($process.ExitCode -eq 1 -and (Get-Content -LiteralPath "$fixture\drive.log" -Raw).Contains('cannot create')) "a drive that does not exist: $(Get-Content -LiteralPath "$fixture\drive.log" -Raw)"
        $process.Dispose()
    }

    # ---- a repository and the preview --------------------------------------------
    $work = Join-Path $fixture ('work Gr' + [char]0x00fc + [char]0x00df)
    Put "$work\ckdocs.yml" "version: 1`nsite:`n  title: Work`n"
    Put "$work\docs\README.md" "# Home`n`n![Later](img/later.png)`n"
    Put "$work\docs\guides\deep.md" "# Deep`n`nFirst.`n"
    InRepository $work @('init', '--quiet', '--initial-branch=main')
    InRepository $work @('add', '-A')
    InRepository $work @('commit', '--quiet', '-m', 'first')
    Put "$work\docs\guides\private.md" "# Not added`n"
    Put "$work\docs\img\later.png" 'png'
    # The output lies in the tree it is built from.
    $process = Start-Process -FilePath $Ckdocs -ArgumentList "serve --root `"$work`" --out `"$work\docs\public`" --port 0" -PassThru -NoNewWindow -RedirectStandardOutput "$fixture\serve.log" -RedirectStandardError "$fixture\serve-error.log"
    $script:serving = $process
    Await 'the preview did not start' { (Log) -match 'serve ready on \d+' }
    $port = [int][regex]::Match((Log), 'serve ready on (\d+)').Groups[1].Value
    Assert ((Log).Contains("image target 'img/later.png' is not tracked by Git")) "an untracked image is not reported: $(Log)"
    Assert (!(Test-Path -LiteralPath "$work\docs\public\img\later.png") -and !(Test-Path -LiteralPath "$work\docs\public\guides\private.html")) 'an untracked file was published'
    Assert ((Request $port 'GET /guides/deep.html').Contains('First.')) 'the page is not served'
    foreach ($path in '/.ckdocs', '/guides\deep.html', '/%2e%2e/ckdocs.yml', '/..%5c..%5cckdocs.yml') {
        Assert (!((Request $port "GET $path") -match '^HTTP/1\.1 200')) "$path was served"
    }
    Assert ((Request $port 'GET /' 'example.test') -match '^HTTP/1\.1 421') 'the preview answered to a foreign host name'
    Assert ((Request $port 'POST /') -match '^HTTP/1\.1 405') 'POST was not refused'

    # Two previews do not share a port, and the second says why.
    $said = Run @('serve', '--root', $tree, '--out', (Join-Path $fixture 'second'), '--port', "$port")
    Assert ($script:code -eq 1 -and $said -match "could not listen on 127\.0\.0\.1:$port`: \S" -and !($said -match 'unknown error')) "a port in use: $said"

    # Connections that send nothing keep nobody else waiting.
    $idle = @(1..20 | ForEach-Object { Connect $port })
    try {
        foreach ($number in 0..9) { Send $idle[$number] "GET / HTTP/1.1`r`nHost: localh" }
        $clock = [Diagnostics.Stopwatch]::StartNew()
        Assert ((Request $port 'GET /guides/deep.html') -match '^HTTP/1\.1 200') 'no answer beside idle connections'
        Assert ($clock.Elapsed.TotalSeconds -lt 5) 'idle connections kept a request waiting'
    } finally { $idle | ForEach-Object { $_.Close() } }

    # One edit is one rebuild, and the event names the page as the browser does.
    $events = Connect $port
    try {
        Send $events "GET /__ckdocs/events HTTP/1.1`r`nHost: localhost`r`n`r`n"
        Receive $events 'event: hello' | Out-Null
        Start-Sleep -Seconds 2
        Assert (([regex]::Matches((Log), '(?m)^Rebuilt ')).Count -eq 0) "a build set off the next one: $(Log)"
        Put "$work\docs\guides\deep.md" "# Deep`n`nSecond.`n"
        $said = Receive $events 'event: reload[\s\S]*\n\n'
        Assert ($said.Contains('"/guides/deep.html"') -and !$said.Contains('\\')) "the changed page is not named: $said"
        Assert ((Request $port 'GET /guides/deep.html').Contains('Second.')) 'the edit is not served'
        # `git add` changes nothing but the index.
        InRepository $work @('add', 'docs/img/later.png')
        $said = Receive $events 'later\.png'
        Assert ($said.Contains('"/img/later.png"')) "the added image is not named: $said"
        Assert ((Request $port 'GET /img/later.png').EndsWith('png')) 'the added image is not served'
    } finally { $events.Close() }
    Stop-Serving
    Write-Output 'Windows ckdocs paths, output and preview tests passed'
} finally {
    Stop-Serving
    $env:TEMP = $oldTemp; $env:TMP = $oldTmp; $env:TMPDIR = $oldTmpdir
    if (Test-Path -LiteralPath $fixture) { Remove-Item -LiteralPath $fixture -Recurse -Force }
}
