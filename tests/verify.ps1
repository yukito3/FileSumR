# Checks the scanner against a directory tree with known contents.
#
#   pwsh tests\verify.ps1 [-Exe path\to\FileSumR.exe]
#
# Builds a fixture under the temp directory (deep paths, a file over 4 GB, a junction, an
# unreadable directory, a directory with 9,000 files, ...), scans it with --bench --dump
# at several thread counts and compares every file and every directory total. The fixture
# is removed afterwards. Exit code 0 means every check passed.
#
# Run from an elevated prompt, it also scans the fixture by reading the MFT (--mft) and
# requires that to give exactly what walking the directories gives.
param(
    [string]$Exe = (Join-Path $PSScriptRoot '..\bin\Release\FileSumR.exe')
)
$ErrorActionPreference = 'Stop'
$Exe = (Resolve-Path -LiteralPath $Exe).Path
$elevated = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)

$root = Join-Path ([IO.Path]::GetTempPath().TrimEnd('\')) ('FileSumR_fixture_' + [guid]::NewGuid().ToString('N').Substring(0, 8))
$lp = '\\?\' + $root
$sid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value

$files = @{}
$dirs = New-Object 'System.Collections.Generic.HashSet[string]'
$failures = New-Object 'System.Collections.Generic.List[string]'

function Add-Dir([string]$rel) {
    [void][IO.Directory]::CreateDirectory("$lp\$rel")
    $p = $rel
    while ($p) {
        [void]$dirs.Add($p)
        $i = $p.LastIndexOf('\')
        if ($i -lt 0) { break }
        $p = $p.Substring(0, $i)
    }
}

function Add-File([string]$rel, [long]$size) {
    $fs = [IO.File]::Create("$lp\$rel")
    try { $fs.SetLength($size) } finally { $fs.Dispose() }
    $files[$rel] = $size
}

function Invoke-Bench([string[]]$benchArgs) {
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $Exe
    $psi.Arguments = ($benchArgs | ForEach-Object { if ($_ -match '[\s()]') { '"' + $_ + '"' } else { $_ } }) -join ' '
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.StandardOutputEncoding = [Text.Encoding]::UTF8
    $psi.CreateNoWindow = $true
    $p = [Diagnostics.Process]::Start($psi)
    $text = $p.StandardOutput.ReadToEnd()
    $p.WaitForExit()

    $head = @{}
    $nodes = @{}
    $inDump = $false
    foreach ($line in ($text -split "`n")) {
        $line = $line.TrimEnd("`r")
        if (-not $line) { continue }
        if ($line.StartsWith('# all nodes')) { $inDump = $true; continue }
        if ($line.StartsWith('#')) { continue }
        $f = $line.Split("`t")
        if ($inDump) {
            $path = $f[6]
            $rel = if ($path.Length -gt $root.Length) { $path.Substring($root.Length + 1) } else { '' }
            if ($nodes.ContainsKey($rel)) { $failures.Add("duplicate node: $rel") }
            $nodes[$rel] = [pscustomobject]@{
                Type = $f[0]; Alloc = [uint64]$f[1]; Size = [uint64]$f[2]
                Files = [uint32]$f[3]; Dirs = [uint32]$f[4]; Flags = [Convert]::ToInt32($f[5], 16)
            }
        } else {
            $head[$f[0]] = ($f[1..($f.Length - 1)] -join ' ')
        }
    }
    [pscustomobject]@{ Exit = $p.ExitCode; Head = $head; Nodes = $nodes }
}

function Check([bool]$ok, [string]$what) {
    if (-not $ok) { $failures.Add($what) }
}

$locked = "$root\locked"
try {
    Write-Host "fixture: $root"
    $sw = [Diagnostics.Stopwatch]::StartNew()

    Add-Dir 'a\b\c'
    Add-File 'a\file1.bin' 1000
    Add-File 'a\file2.bin' 5000
    Add-File 'a\b\big.bin' 300000
    $jp = -join ([char]0x65E5, [char]0x672C, [char]0x8A9E, [char]0x30D5, [char]0x30A1, [char]0x30A4, [char]0x30EB)
    Add-File "a\b\$jp.txt" 123
    Add-Dir "$jp dir"
    Add-File "$jp dir\x y.dat" 4242
    Add-Dir 'empty'
    Add-File 'zero.dat' 0
    Add-File 'hidden.dat' 4096
    [IO.File]::SetAttributes("$root\hidden.dat", [IO.FileAttributes]::Hidden)

    # Larger than 4 GB, but sparse so it takes no disk space.
    [IO.File]::Create("$root\sparse5g.bin").Dispose()
    & fsutil sparse setflag "$root\sparse5g.bin" | Out-Null
    $fs = [IO.File]::Open("$root\sparse5g.bin", 'Open', 'Write')
    try { $fs.SetLength(5368709137) } finally { $fs.Dispose() }
    $files['sparse5g.bin'] = 5368709137

    # More entries than one enumeration buffer and than one node slab.
    Add-Dir 'many'
    for ($i = 0; $i -lt 9000; $i++) { Add-File ('many\f{0:D5}.txt' -f $i) ($i % 7) }

    # Far beyond MAX_PATH.
    $deep = 'deep'
    for ($i = 0; $i -lt 40; $i++) { $deep += '\level_{0:D2}_abcdefghij' -f $i }
    Add-Dir $deep
    Add-File "$deep\deep.bin" 777

    Add-Dir 'wide'
    for ($i = 0; $i -lt 200; $i++) {
        $d = 'wide\d{0:D3}' -f $i
        Add-Dir $d
        for ($j = 0; $j -lt 20; $j++) { Add-File ("$d\f{0:D2}.bin" -f $j) (100 * ($j + 1) + $i) }
        for ($k = 0; $k -lt 3; $k++) {
            Add-Dir "$d\s$k"
            for ($j = 0; $j -lt 5; $j++) { Add-File "$d\s$k\g$j.bin" (1 + $i + $k + $j) }
        }
    }

    # A junction: listed as a directory, never followed.
    & $env:ComSpec /c mklink /J "$root\link_to_a" "$root\a" | Out-Null
    [void]$dirs.Add('link_to_a')

    # A directory the scanner is not allowed to list. An elevated scan reads it anyway.
    [void][IO.Directory]::CreateDirectory($locked)
    [IO.File]::Create("$locked\secret.bin").Dispose()
    & icacls $locked /deny "*${sid}:(RD)" | Out-Null
    [void]$dirs.Add('locked')
    if ($elevated) { $files['locked\secret.bin'] = 0 }
    $expectedErrors = if ($elevated) { '0' } else { '1' }

    Write-Host ("fixture built in {0:N1} s: {1} files, {2} dirs (elevated: {3})" -f $sw.Elapsed.TotalSeconds, $files.Count, $dirs.Count, $elevated)

    # Expected subtree totals per directory.
    $exp = @{}
    $exp[''] = [pscustomobject]@{ Size = [uint64]0; Files = 0; Dirs = 0 }
    foreach ($d in $dirs) { $exp[$d] = [pscustomobject]@{ Size = [uint64]0; Files = 0; Dirs = 0 } }
    foreach ($kv in $files.GetEnumerator()) {
        $p = $kv.Key
        while ($true) {
            $i = $p.LastIndexOf('\')
            $p = if ($i -lt 0) { '' } else { $p.Substring(0, $i) }
            $exp[$p].Size += [uint64]$kv.Value
            $exp[$p].Files++
            if (-not $p) { break }
        }
    }
    foreach ($d in $dirs) {
        $p = $d
        while ($true) {
            $i = $p.LastIndexOf('\')
            $p = if ($i -lt 0) { '' } else { $p.Substring(0, $i) }
            $exp[$p].Dirs++
            if (-not $p) { break }
        }
    }

    $runs = @(
        @{ Name = 'default'; Args = @('--bench', $root, '--verify', '--dump') },
        @{ Name = 'threads1'; Args = @('--bench', $root, '--verify', '--dump', '--threads', '1') },
        @{ Name = 'threads64'; Args = @('--bench', $root, '--verify', '--dump', '--threads', '64') },
        @{ Name = 'logical'; Args = @('--bench', $root, '--verify', '--dump', '--logical') },
        @{ Name = 'trailing-slash'; Args = @('--bench', "$root\.\", '--verify', '--dump') }
    )
    if ($elevated) {
        # The MFT is read from the disk, so what was just created has to be written out first.
        Add-Type -Namespace FileSumRTest -Name Native -MemberDefinition @'
[DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)]
public static extern Microsoft.Win32.SafeHandles.SafeFileHandle CreateFileW(string name, uint access, uint share, IntPtr sa, uint disposition, uint flags, IntPtr template);
[DllImport("kernel32", SetLastError = true)]
public static extern bool FlushFileBuffers(Microsoft.Win32.SafeHandles.SafeFileHandle handle);
'@
        $volume = [FileSumRTest.Native]::CreateFileW('\\.\' + $root.Substring(0, 2), [uint32]3221225472, 3, [IntPtr]::Zero, 3, 0, [IntPtr]::Zero)
        $flushed = (-not $volume.IsInvalid) -and [FileSumRTest.Native]::FlushFileBuffers($volume)
        $volume.Dispose()
        Write-Host "volume flushed: $flushed"

        $runs += @(
            @{ Name = 'mft'; Mft = $true; Args = @('--bench', $root, '--verify', '--dump', '--mft') },
            @{ Name = 'mft-threads1'; Mft = $true; Args = @('--bench', $root, '--verify', '--dump', '--mft', '--threads', '1') },
            @{ Name = 'mft-logical'; Mft = $true; Args = @('--bench', $root, '--verify', '--dump', '--mft', '--logical') }
        )
    }

    $baseline = $null
    foreach ($run in $runs) {
        $r = Invoke-Bench $run.Args
        $n = $run.Name
        $before = $failures.Count
        $expectedMode = if ($run.Mft) { 'mft' } else { 'walk' }

        Check ($r.Exit -eq 0) "[$n] exit code $($r.Exit)"
        Check ($r.Head['mode'] -eq $expectedMode) "[$n] mode: $($r.Head['mode']) expected $expectedMode"
        Check ($r.Head['verify'] -like 'OK*') "[$n] verify: $($r.Head['verify'])"
        Check ($r.Head['incomplete'] -eq '0') "[$n] incomplete: $($r.Head['incomplete'])"
        Check ($r.Head['errors'] -eq $expectedErrors) "[$n] errors: $($r.Head['errors']) expected $expectedErrors"
        Check ([int]$r.Head['files'] -eq $files.Count) "[$n] files: $($r.Head['files']) expected $($files.Count)"
        Check ([int]$r.Head['dirs'] -eq $dirs.Count) "[$n] dirs: $($r.Head['dirs']) expected $($dirs.Count)"
        Check ([uint64]$r.Head['size_bytes'] -eq $exp[''].Size) "[$n] size: $($r.Head['size_bytes']) expected $($exp[''].Size)"
        Check ($r.Nodes.Count -eq $files.Count + $dirs.Count + 1) "[$n] node count: $($r.Nodes.Count) expected $($files.Count + $dirs.Count + 1)"

        foreach ($kv in $files.GetEnumerator()) {
            $node = $r.Nodes[$kv.Key]
            if (-not $node) { $failures.Add("[$n] missing file: $($kv.Key)"); continue }
            if ($node.Type -ne 'F' -or $node.Size -ne [uint64]$kv.Value) {
                $failures.Add("[$n] file $($kv.Key): type $($node.Type) size $($node.Size) expected $($kv.Value)")
            }
        }
        foreach ($d in @('') + @($dirs)) {
            $node = $r.Nodes[$d]
            if (-not $node) { $failures.Add("[$n] missing dir: $d"); continue }
            $e = $exp[$d]
            if ($node.Type -ne 'D' -or $node.Size -ne $e.Size -or $node.Files -ne $e.Files -or $node.Dirs -ne $e.Dirs) {
                $failures.Add("[$n] dir '$d': size $($node.Size)/$($e.Size) files $($node.Files)/$($e.Files) dirs $($node.Dirs)/$($e.Dirs)")
            }
        }
        foreach ($k in $r.Nodes.Keys) {
            if ($k -and -not $files.ContainsKey($k) -and -not $dirs.Contains($k)) { $failures.Add("[$n] unexpected node: $k") }
        }

        Check (($r.Nodes['link_to_a'].Flags -band 0x03) -eq 0x03) "[$n] junction flags: $($r.Nodes['link_to_a'].Flags)"
        Check ((($r.Nodes['locked'].Flags -band 0x04) -ne 0) -ne $elevated) "[$n] locked flags: $($r.Nodes['locked'].Flags)"
        Check (($r.Nodes['hidden.dat'].Flags -band 0x08) -eq 0x08) "[$n] hidden flags: $($r.Nodes['hidden.dat'].Flags)"
        Check (($r.Nodes['a'].Flags -band 0x06) -eq 0) "[$n] plain dir flags: $($r.Nodes['a'].Flags)"
        Check ($r.Nodes['sparse5g.bin'].Alloc -lt 1MB) "[$n] sparse alloc: $($r.Nodes['sparse5g.bin'].Alloc)"
        Check ($r.Nodes['a\b\big.bin'].Alloc -ge 300000 -and $r.Nodes['a\b\big.bin'].Alloc -lt 400000) "[$n] big.bin alloc: $($r.Nodes['a\b\big.bin'].Alloc)"

        if ($null -eq $baseline) {
            $baseline = $r
        } else {
            foreach ($k in $baseline.Nodes.Keys) {
                $x = $baseline.Nodes[$k]; $y = $r.Nodes[$k]
                if ($y -and ($x.Alloc -ne $y.Alloc -or $x.Size -ne $y.Size -or $x.Flags -ne $y.Flags)) {
                    $failures.Add("[$n] differs from default run: $k")
                }
            }
        }

        $state = if ($failures.Count -eq $before) { 'PASS' } else { 'FAIL' }
        Write-Host ("{0,-15} {1}  {2,8} ms  mode={3,-4} threads={4}  files={5} dirs={6} size={7} alloc={8}" -f $n, $state,
            $r.Head['elapsed_ms'], $r.Head['mode'], $r.Head['threads'], $r.Head['files'], $r.Head['dirs'], $r.Head['size_bytes'], $r.Head['alloc_bytes'])
    }

    $r = Invoke-Bench @('--bench', "$root\no_such_dir")
    Check ($r.Exit -eq 2) "[missing] exit code $($r.Exit), expected 2"
    Write-Host ("{0,-15} exit={1}" -f 'missing-dir', $r.Exit)

    if (-not $elevated) {
        # Reading the MFT takes administrator rights; asking for it without them must fail cleanly.
        $r = Invoke-Bench @('--bench', $root, '--mft')
        Check ($r.Exit -eq 4) "[mft-denied] exit code $($r.Exit), expected 4"
        Write-Host ("{0,-15} exit={1}" -f 'mft-denied', $r.Exit)
    }
}
finally {
    if (Test-Path -LiteralPath $locked) { & icacls $locked /reset | Out-Null }
    if (Test-Path -LiteralPath "$root\link_to_a") { [IO.Directory]::Delete("$root\link_to_a", $false) }
    if (Test-Path -LiteralPath $root) { [IO.Directory]::Delete($lp, $true) }
    Write-Host ("cleanup: fixture removed = {0}" -f (-not (Test-Path -LiteralPath $root)))
}

Write-Host ''
if ($failures.Count) {
    Write-Host "FAILURES: $($failures.Count)"
    $failures | Select-Object -First 40 | ForEach-Object { Write-Host "  $_" }
    exit 1
}
Write-Host 'ALL CHECKS PASSED'
