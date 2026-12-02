param(
    [switch]$SkipBuild,
    [switch]$Runtime,
    [switch]$Fleet,
    [switch]$EntropyUnavailable,
    [switch]$StackProtectorOnly,
    [switch]$UnixSocketOnly,
    [switch]$DnsOnly,
    [string]$BaseSmokePath,
    [string]$RustSmokePath,
    [switch]$GpuTest,
    [switch]$DesktopGpuTest,
    [switch]$DesktopInputTest,
    [switch]$V8Gpu,
    [string[]]$ImageFile = @(), # "chemin_hote=/destination/dans/l/image" (dossier parent cree)
    [int]$QmpPort = 4489,
    [string]$ContentShellPath,
    [string]$ContentShellUrl = "https://google.fr/",
    [switch]$MeasureBoot,
    [string]$V8SmokePath,
    [string]$V8Script,
    [string]$V8Marker = "Hello, World!",
    [string]$V8Flags = "",
    [string]$V8Args = "", # arguments passes au programme -V8SmokePath (ex. une URL)
    [string]$MojoSmokePath,
    [switch]$MojoBindings,
    [string]$BaseNativeDirectory,
    [string[]]$BaseSmokeTargets = @("base_smoke", "atomic_smoke", "file_comparison_smoke",
        "stack_trace_smoke", "process_smoke", "discardable_capability_smoke", "thread_smoke", "elf_reader_smoke", "io_pump_smoke"),
    [switch]$BaseSmokeOnly,
    [switch]$ComplexCpp,
    [int]$ComplexRuns = 1,
    [string]$Cpu = "qemu64",
    [ValidateRange(1, 16)][int]$Smp = 1,
    # tcg : emulation logicielle (defaut) ; whpx : Windows Hypervisor Platform ;
    # auto : whpx puis repli QEMU natif sur tcg si l'accelerateur ne s'initialise pas.
    [ValidateSet("tcg", "whpx", "auto")]
    [string]$Accel = "tcg",
    [string]$Qemu = "C:\Program Files\qemu\qemu-system-x86_64.exe",
    [string]$OutputDirectory = (Join-Path ([IO.Path]::GetTempPath()) ("alos-vm-" + [guid]::NewGuid())),
    [int]$TimeoutSeconds = 180,
    # Taille de bloc ext4 de l'image de test (0 : choix de mkfs.ext4).
    [ValidateSet(0, 1024, 2048, 4096)][int]$BlockSize = 0,
    # Commit JBD2 sans checkpoint : le journal reste plein a l'arret brutal
    # de QEMU, ce qui verifie le rejeu par e2fsck.
    [switch]$JournalReplayTest
)

$ErrorActionPreference = "Stop"
if ($DesktopInputTest) { $DesktopGpuTest = [switch]$true }
if ($MojoBindings -and -not $MojoSmokePath) {
    throw "MojoBindings exige le chemin du smoke genere."
}
if ($StackProtectorOnly -and ($Runtime -or $ComplexCpp)) {
    throw "StackProtectorOnly est une suite isolee, incompatible avec Runtime/ComplexCpp."
}
if ($BaseSmokePath -and $BaseNativeDirectory) {
    throw "Choisir BaseSmokePath ou BaseNativeDirectory."
}
if ($MeasureBoot -and -not $ContentShellPath) {
    throw "MeasureBoot exige ContentShellPath."
}
if ($ContentShellPath) {
    if ($BaseSmokePath -or $BaseNativeDirectory -or $RustSmokePath -or $V8SmokePath -or
        $GpuTest -or $DesktopGpuTest -or $V8Gpu) {
        throw "ContentShellPath est une suite isolee."
    }
    $contentUri = $null
    if (-not [Uri]::TryCreate($ContentShellUrl, [UriKind]::Absolute, [ref]$contentUri) -or
        $contentUri.Scheme -notin @("http", "https", "file", "about") -or $contentUri.UserInfo) {
        throw "ContentShellUrl exige une URL HTTP(S) ou file sans identifiants."
    }
    if ($contentUri.Scheme -eq "about") {
        # Page vide : l'origine journalisee est about:blank ou null.
        $contentOriginPattern = "(?:about:blank|null)"
        $contentFinalOriginPattern = $contentOriginPattern
    } elseif ($contentUri.Scheme -eq "file") {
        $contentOriginPattern = "file://"
        $contentFinalOriginPattern = $contentOriginPattern
    } else {
        $contentHost = [regex]::Escape(($contentUri.IdnHost -replace '^www\.', ''))
        $contentPort = if ($contentUri.IsDefaultPort) { "" } else { ":$($contentUri.Port)" }
        $contentOriginPattern = "$($contentUri.Scheme)://(?:www\.)?${contentHost}${contentPort}"
        $contentFinalOriginPattern = $contentOriginPattern
    }
    if ($contentUri.Scheme -eq "https" -and $contentUri.IsDefaultPort -and
        $contentUri.IdnHost -in @("google.fr", "www.google.fr")) {
        # Google redirige google.fr vers www.google.com selon le deploiement.
        $contentFinalOriginPattern = "(?:$contentOriginPattern|https://www\.google\.com)"
    }
    $contentPaintPattern = "ALOS content_shell: first paint $contentOriginPattern -> (?<final_origin>$contentFinalOriginPattern)\s*$"
    $BaseSmokeOnly = $true
    if (-not $PSBoundParameters.ContainsKey("TimeoutSeconds")) { $TimeoutSeconds = 360 }
}
$hasBaseSmoke = [bool]($BaseSmokePath -or $BaseNativeDirectory -or $RustSmokePath -or $V8SmokePath -or $ContentShellPath)
if ($MojoSmokePath -and ($hasBaseSmoke -or $Runtime -or $Fleet -or $ComplexCpp -or
    $StackProtectorOnly -or $UnixSocketOnly -or $EntropyUnavailable)) {
    throw "MojoSmokePath est une suite isolee avec source d'entropie reelle."
}
$hasNativeSmoke = [bool]($hasBaseSmoke -or $MojoSmokePath)
if ($UnixSocketOnly -and ($Runtime -or $Fleet -or $ComplexCpp -or
    $StackProtectorOnly -or $hasBaseSmoke -or $DnsOnly)) {
    throw "UnixSocketOnly est une suite isolee."
}
if ($DnsOnly -and ($Runtime -or $Fleet -or $ComplexCpp -or
    $StackProtectorOnly -or $hasBaseSmoke -or $MojoSmokePath -or
    $EntropyUnavailable)) {
    throw "DnsOnly est une suite isolee avec reseau/DNS reel."
}
if ($BaseSmokeOnly -and (-not $hasBaseSmoke -or $Runtime -or $Fleet -or
    $ComplexCpp -or $StackProtectorOnly)) {
    throw "BaseSmokeOnly exige BaseSmokePath et une suite isolee."
}
if ($hasBaseSmoke -and $EntropyUnavailable) {
    throw "Le smoke Base protege exige une vraie source d'entropie."
}
if ($DesktopGpuTest) { $GpuTest = [switch]$true }
if ($GpuTest -and ($Runtime -or $Fleet -or $ComplexCpp -or $StackProtectorOnly -or
    $UnixSocketOnly -or $DnsOnly -or $V8SmokePath -or $BaseSmokePath -or
    $RustSmokePath -or $MojoSmokePath -or $BaseNativeDirectory)) {
    throw "GpuTest est une suite isolee."
}
$repo = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..")).Path
New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
$output = (Resolve-Path $OutputDirectory).Path
$log = Join-Path $output "serial.log"

function Read-Serial {
    $stream = [IO.FileStream]::new($log, [IO.FileMode]::Open,
        [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
    $reader = [IO.StreamReader]::new($stream)
    try { return $reader.ReadToEnd() } finally { $reader.Dispose() }
}

if ($MeasureBoot) {
    $bootPatterns = [ordered]@{
        kernel_entry = '\[KERNEL\] Early serial logging active'
        kernel_ready = '\[KERNEL\] Checking startup script'
        desktop_exec = '(?m)\[EXEC\]\s+/bin/gui\s*$'
        desktop_frame = 'gui: initial frame submitted'
        chromium_exec = '(?m)\[EXEC\]\s+/bin/content_shell\s*$'
        navigation_start = "(?m)ALOS content_shell: navigation start $contentOriginPattern\s*$"
        navigation_commit = "(?m)ALOS content_shell: navigation $contentFinalOriginPattern committed=1 net_error=0\s*$"
        first_paint = "(?m)$contentPaintPattern"
        load_peak_rss = "(?m)ALOS content_shell: load peak resident KiB (?<peak>\d+) $contentFinalOriginPattern\s*$"
        document_onload = "(?m)ALOS content_shell: document onload $contentFinalOriginPattern\s*$"
    }
    $bootEvents = [ordered]@{}
    foreach ($name in $bootPatterns.Keys) { $bootEvents[$name] = $null }
}

function Write-BootTimings([switch]$AllowMissingOnload) {
    $missing = @($bootEvents.Keys | Where-Object { $null -eq $bootEvents[$_] })
    $requiredMissing = @($missing | Where-Object {
        -not $AllowMissingOnload -or $_ -notin @("document_onload", "load_peak_rss")
    })
    if ($requiredMissing.Count) {
        throw "Mesure incomplete (marqueurs manquants: $($requiredMissing -join ', ')). Verifier la navigation et les binaires instrumentes ; journal : $log"
    }
    $paint = [regex]::Match($text, "(?m)$contentPaintPattern")
    if (-not $paint.Success) { throw "Origine finale du rendu introuvable : $log" }
    $peakRss = [regex]::Match($text, $bootPatterns.load_peak_rss)
    if (($peakRss.Success -and [long]$peakRss.Groups["peak"].Value -le 0) -or
        (-not $peakRss.Success -and -not $AllowMissingOnload)) {
        throw "Pic RSS Chromium introuvable ou invalide : $log"
    }
    if ($text -match '\[SMP\] SMP scheduling active, CPUs running user threads:\s*(\d+)') {
        $onlineUserCpus = [int]$Matches[1]
    } elseif ($text -match '\[SMP\] User threads run on the BSP only') {
        $onlineUserCpus = 1
    } else {
        throw "Nombre de CPU utilisateur actif introuvable : $log"
    }
    if ($onlineUserCpus -lt 1 -or $onlineUserCpus -gt $Smp) {
        throw "Nombre de CPU utilisateur incoherent : $onlineUserCpus demandes=$Smp ($log)"
    }
    function Duration([string]$from, [string]$to) {
        $elapsed = $bootEvents[$to] - $bootEvents[$from]
        if ($elapsed -lt 0) { throw "Ordre de marqueurs incoherent : $from -> $to ($log)" }
        return $elapsed
    }
    $onloadDuration = if ($null -ne $bootEvents.document_onload) {
        Duration "navigation_start" "document_onload"
    } else { $null }
    $report = [ordered]@{
        requested_accelerator = $Accel
        cpu = $Cpu
        cpus = $Smp
        online_user_cpus = $onlineUserCpus
        origin = $contentUri.GetLeftPart([UriPartial]::Authority)
        final_origin = $paint.Groups["final_origin"].Value
        serial_poll_interval_ms = 100
        document_onload_observed = ($null -ne $bootEvents.document_onload)
        load_peak_rss_kib = if ($peakRss.Success) { [long]$peakRss.Groups["peak"].Value } else { $null }
        host_elapsed_ms = $bootEvents
        intervals_ms = [ordered]@{
            qemu_to_kernel_entry = $bootEvents.kernel_entry
            kernel_entry_to_startup_check = (Duration "kernel_entry" "kernel_ready")
            qemu_to_desktop_first_frame = $bootEvents.desktop_frame
            desktop_exec_to_first_frame = (Duration "desktop_exec" "desktop_frame")
            chromium_exec_to_navigation_start = (Duration "chromium_exec" "navigation_start")
            navigation_start_to_commit = (Duration "navigation_start" "navigation_commit")
            navigation_start_to_first_paint = (Duration "navigation_start" "first_paint")
            navigation_start_to_document_onload = $onloadDuration
            commit_to_first_paint = (Duration "navigation_commit" "first_paint")
        }
    }
    $report | ConvertTo-Json -Depth 4 | Set-Content -LiteralPath (Join-Path $output "boot-timings.json") -Encoding UTF8
    Write-Host "Mesures murales hote (ms, scrutation serie 100 ms) : $output\boot-timings.json"
    Write-Host ("Noyau={0} ms ; bureau={1} ms ; Chromium={2} ms ; premier rendu={3} ms ; onload={4} ms ; pic RSS au chargement={5} KiB" -f
        $report.intervals_ms.kernel_entry_to_startup_check,
        $report.intervals_ms.desktop_exec_to_first_frame,
        $report.intervals_ms.chromium_exec_to_navigation_start,
        $report.intervals_ms.navigation_start_to_first_paint,
        $report.intervals_ms.navigation_start_to_document_onload,
        $report.load_peak_rss_kib)
}

function Assert-WideConsoleBytes {
    $stream = [IO.FileStream]::new($log, [IO.FileMode]::Open,
        [IO.FileAccess]::Read, [IO.FileShare]::ReadWrite)
    $memory = [IO.MemoryStream]::new()
    try {
        $stream.CopyTo($memory)
        $bytes = $memory.ToArray()
    } finally { $memory.Dispose(); $stream.Dispose() }
    $expected = [Text.Encoding]::ASCII.GetBytes("wide-format-test: console-bytes[") +
        [byte[]](0xc3,0xa9,0xf0,0x9f,0x98,0x80,0) +
        [Text.Encoding]::ASCII.GetBytes("]console-bytes-end")
    $matches = 0
    for ($i = 0; $i -le $bytes.Length - $expected.Length; $i++) {
        $j = 0
        while ($j -lt $expected.Length -and $bytes[$i + $j] -eq $expected[$j]) { $j++ }
        if ($j -eq $expected.Length) { $matches++ }
    }
    if ($matches -ne 1) { throw "Octets console wide incorrects (matches=$matches) : $log" }
}

if (-not (Test-Path $Qemu)) { throw "QEMU introuvable : $Qemu" }
if (-not $SkipBuild) {
    docker run --rm -v "${repo}:/root/env" alos-runtime sh -c `
        'make -B -s alos.elf && make -B -s -C src/userland all && make -s fs_root && make -s iso -o disk.img -o verify-gui-image' `
        *> (Join-Path $output "build.log")
    if ($LASTEXITCODE -ne 0) { throw "Build echoue : $output\build.log" }
}
if ($ComplexCpp) {
    if ($ComplexRuns -lt 1 -or $ComplexRuns -gt 100) { throw "ComplexRuns doit etre entre 1 et 100." }
    $complex = Join-Path $repo "src\userland\complex-cpp-test"
    if (-not (Test-Path $complex)) { throw "complex-cpp-test non compile : $complex" }
    Copy-Item -LiteralPath $complex -Destination (Join-Path $repo "fs_root\bin\complex-cpp-test")
}

# Ne jamais reformater le disque de travail de l'utilisateur.
$startup = @"
echo vm-suite-begin
mmap-test
fork-test
cow-test
exec-test
threads-test
smp-test
ls /bin
ping 10.0.2.2 -c 1
net-info-test
ext4-test
echo vm-suite-complete
"@
if ($Runtime) {
    $startup = @"
echo vm-suite-begin
simd-context-test
simd-context-test
simd-context-test
tls-test
tls-test
tls-test
time-test
strtod-test
printf-test
wide-format-test
pthread-test
pthread-test
pthread-rwlock-test
semaphore-test
rusage-test
pthread-attr-test
thread-id-test
calendar-test
env-test
uname-test
libc-common-test
libm-complete-test
fd-io-test
fs-metadata-test
crt-cxx-test
tls-cxx-test
mmap-test
fork-test
cow-test
exec-test
threads-test
smp-test
ls /bin
ping 10.0.2.2 -c 1
net-info-test
echo vm-suite-complete
"@
}
if ($ComplexCpp) {
    $startup = $startup.Replace("echo vm-suite-complete", ("complex-cpp-test`n" * $ComplexRuns) +
        "echo vm-suite-complete")
}
if ($Fleet) {
    $entropyCommand = if ($EntropyUnavailable) { "entropy-test --unavailable" } else { "entropy-test" }
    $protectorCommand = if ($EntropyUnavailable) {
        "stack-protector-driver --unavailable"
    } else { "stack-protector-driver" }
    $startup = $startup.Replace("echo vm-suite-complete",
        "base-math-test`n$protectorCommand`necho vm-suite-complete")
    $startup = $startup.Replace("echo vm-suite-complete",
        "posix-file-test`nstdio-file-test`npositional-io-test`npath-match-test`nmincore-test`nsystem-info-test`nvector-io-test`nshared-memory-test`nresource-test`nnative-compat-test`nfs-attributes-test`nmsync-test`nprocess-control-test`npath-ops-test`nint128-runtime-test`nunix-socket-test`nepoll-test`nipc-poll-test`nlock-test`npipe-test`nsocket-test`nudp-test`ninet-test`n$entropyCommand`necho vm-suite-complete")
}
if ($StackProtectorOnly) {
    $command = if ($EntropyUnavailable) {
        "stack-protector-driver --unavailable"
    } else { "stack-protector-driver" }
    $startup = "echo vm-suite-begin`nbase-math-test`n$command`necho vm-suite-complete"
}
if ($UnixSocketOnly) {
    $startup = "echo vm-suite-begin`nint128-runtime-test`nunix-socket-test`necho vm-suite-complete"
}
if ($DnsOnly) {
    $startup = "echo vm-suite-begin`ninet-test --dns`nudp-test --dns`necho vm-suite-complete"
}
if ($GpuTest) {
    $test = if ($DesktopGpuTest) { "desktop-gpu-test" } else { "gpu-test" }
    $startup = "echo vm-suite-begin`n$test`necho vm-suite-complete"
}
$basePrograms = @()
if ($hasNativeSmoke) {
    if ($MojoSmokePath) {
        $basePrograms = @(@{ Path = (Resolve-Path -LiteralPath $MojoSmokePath).Path
            Name = "chromium-mojo-smoke"; Marker = "chromium-mojo-smoke: PASS" })
        if ($MojoBindings) {
            $basePrograms[0].Name = "chromium-mojo-bindings-smoke"
            $basePrograms[0].Marker = "chromium-mojo-bindings-smoke: PASS"
        }
    } elseif ($ContentShellPath) {
        $shellBinary = (Resolve-Path -LiteralPath $ContentShellPath).Path
        $shellBuild = Split-Path -Parent $shellBinary
        foreach ($asset in @("icudtl.dat", "content_shell.pak")) {
            $assetPath = Join-Path $shellBuild $asset
            if (-not (Test-Path -LiteralPath $assetPath -PathType Leaf)) {
                throw "Ressource content_shell manquante : $assetPath"
            }
            $ImageFile += "$assetPath=/share/chromium/$asset"
        }
        foreach ($snapshot in @("snapshot_blob.bin", "v8_context_snapshot.bin")) {
            $snapshotPath = Join-Path $shellBuild $snapshot
            if (Test-Path -LiteralPath $snapshotPath -PathType Leaf) {
                $ImageFile += "$snapshotPath=/share/chromium/$snapshot"
            }
        }
        $systemFont = Join-Path $repo "src\userland\gui\fonts\system_font.ttf"
        $ImageFile += "$systemFont=/fonts/system_font.ttf"
        $flags = "--single-process --no-sandbox --in-process-gpu --disable-gpu --ozone-platform=alos --enable-logging=stderr --vmodule=shell=1"
        $basePrograms = @(@{
            Path = $shellBinary
            Name = "content_shell"
            Command = "desktop-gpu-test /bin/content_shell $flags $($contentUri.AbsoluteUri)"
        })
    } elseif ($V8SmokePath) {
        # v8_hello_world (sample V8 officiel) : cree un isolate et evalue du JS.
        $basePrograms = @(@{ Path = (Resolve-Path -LiteralPath $V8SmokePath).Path
            Name = "v8-hello-world"; Marker = $V8Marker })
        if ($V8Args -and -not $V8Script) { $basePrograms[0].Command = ("v8-hello-world $V8Args").Trim() }
        if ($V8Script) {
            # Shell V8 (samples/shell.cc) : evalue /test.js (copie du script).
            $basePrograms[0].Name = "v8-shell"
            $basePrograms[0].Command = ("v8-shell $V8Flags /test.js").Replace("  ", " ")
            Copy-Item -LiteralPath (Resolve-Path -LiteralPath $V8Script).Path -Destination (Join-Path $output "test.js")
        }
    } elseif ($RustSmokePath) {
        $basePrograms = @(@{ Path = (Resolve-Path -LiteralPath $RustSmokePath).Path
            Name = "chromium-rust-smoke"; Marker = "chromium-rust-smoke: PASS" })
    } elseif ($BaseSmokePath) {
        $basePrograms = @(@{ Path = (Resolve-Path -LiteralPath $BaseSmokePath).Path
            Name = "chromium-base-smoke"; Marker = "chromium-base-smoke: Time PASS" })
    } else {
        $availableTests = @(
            @{ File = "base_smoke"; Name = "chromium-base-smoke"; Marker = "chromium-base-smoke: Time PASS" },
            @{ File = "atomic_smoke"; Name = "chromium-atomic-smoke"; Marker = "nativeatomic-runtime-test: PASS" },
            @{ File = "file_comparison_smoke"; Name = "chromium-file-smoke"; Marker = "nativefile-comparison-test: PASS" },
            @{ File = "stack_trace_smoke"; Name = "chromium-stack-smoke"; Marker = "chromium-stack-trace-smoke: PASS" },
            @{ File = "process_smoke"; Name = "chromium-process-smoke"; Marker = "chromium-process-smoke: PASS" },
            @{ File = "discardable_capability_smoke"; Name = "chromium-discardable-smoke"; Marker = "chromium-discardable-smoke: PASS" },
            @{ File = "thread_smoke"; Name = "chromium-thread-smoke"; Marker = "chromium-thread-smoke: PASS" },
            @{ File = "elf_reader_smoke"; Name = "chromium-elf-smoke"; Marker = "chromium-elf-reader-smoke: PASS" },
            @{ File = "io_pump_smoke"; Name = "chromium-io-smoke"; Marker = "base-io-pump-smoke: PASS" }
        )
        if (-not $BaseSmokeTargets.Count -or
            @($BaseSmokeTargets | Select-Object -Unique).Count -ne $BaseSmokeTargets.Count) {
            throw "Liste des smokes Base vide ou dupliquee."
        }
        foreach ($target in $BaseSmokeTargets) {
            $test = $availableTests | Where-Object { $_.File -eq $target }
            if (-not $test) { throw "Smoke Base inconnu : $target" }
            $basePrograms += @{ Path = (Resolve-Path -LiteralPath (
                Join-Path $BaseNativeDirectory $test.File)).Path
                Name = $test.Name; Marker = $test.Marker }
        }
    }
    if ($V8SmokePath -and (Test-Path (Join-Path (Split-Path -Parent (Resolve-Path -LiteralPath $V8SmokePath).Path) "snapshot_blob.bin"))) {
        # Le snapshot V8 externe est cherche a cote de l'executable / du cwd.
        Copy-Item -LiteralPath (Join-Path (Split-Path -Parent (Resolve-Path -LiteralPath $V8SmokePath).Path) "snapshot_blob.bin") -Destination (Join-Path $output "snapshot_blob.bin")
    }
    $imageFileCommands = @()
    $imageIndex = 0
    foreach ($entry in $ImageFile) {
        $hostPath, $imagePath = $entry -split "=", 2
        if (-not $imagePath -or -not $imagePath.StartsWith("/")) { throw "ImageFile attend chemin_hote=/chemin/image : $entry" }
        $staged = "imagefile$imageIndex"
        Copy-Item -LiteralPath (Resolve-Path -LiteralPath $hostPath).Path -Destination (Join-Path $output $staged)
        $parent = $imagePath.Substring(0, $imagePath.LastIndexOf("/"))
        if ($parent) { $imageFileCommands += "debugfs -w -R `"mkdir $parent`" /artifacts/test.disk" }
        $imageFileCommands += "debugfs -w -R `"write /artifacts/$staged $imagePath`" /artifacts/test.disk"
        $imageIndex++
    }
    foreach ($program in $basePrograms) {
        Copy-Item -LiteralPath $program.Path -Destination (Join-Path $output $program.Name)
        docker run --rm -v "${output}:/artifacts" alos-runtime `
            strip $(if ($V8SmokePath -or $ContentShellPath) { "--strip-all" } else { "--strip-debug" }) "/artifacts/$($program.Name)"
        if ($LASTEXITCODE) { throw "Strip copie smoke echoue : $($program.Name)" }
    }
    $commands = ($basePrograms | ForEach-Object { if ($_.Command) { $_.Command } else { $_.Name } }) -join "`n"
    if ($BaseSmokeOnly -or $MojoSmokePath) {
        $startup = "echo vm-suite-begin`n$commands`necho vm-suite-complete"
    } else {
        $startup = $startup.Replace("echo vm-suite-complete",
            "$commands`necho vm-suite-complete")
    }
}
[IO.File]::WriteAllText((Join-Path $output "startup.sh"), $startup.Replace("`r", "") + "`n")
[IO.File]::WriteAllBytes((Join-Path $output "wide-io-valid"), [byte[]](0xc3,0xa9,0xf0,0x9f,0x98,0x80,0))
[IO.File]::WriteAllBytes((Join-Path $output "wide-io-output"), [byte[]](33,33,33,33,33,33,33))
[IO.File]::WriteAllBytes((Join-Path $output "wide-io-invalid"), [byte[]](0xff))
[IO.File]::WriteAllBytes((Join-Path $output "wide-io-incomplete"), [byte[]](0xc3))
[IO.File]::WriteAllBytes((Join-Path $output "fd-io-data"),
    [Text.Encoding]::ASCII.GetBytes("fixture-" + ("." * 24)))
[IO.File]::WriteAllBytes((Join-Path $output "fd-io-zero"), [byte[]]@())
[IO.File]::WriteAllBytes((Join-Path $output "metadata-payload"),
    [Text.Encoding]::ASCII.GetBytes("metadata-fixture`n"))
[IO.File]::WriteAllBytes((Join-Path $output "metadata-malformed"), [byte[]](0x78))
$metadataCommands = @(
    "mkdir /metadata-fixture",
    "mkdir /posix-test",
    "mkdir /metadata-fixture/empty",
    "write /artifacts/metadata-payload /metadata-fixture/payload",
    "set_inode_field /metadata-fixture/payload mode 0100640",
    "set_inode_field /metadata-fixture/payload uid 42",
    "set_inode_field /metadata-fixture/payload gid 43",
    "set_inode_field /metadata-fixture/payload atime 1700000001",
    "set_inode_field /metadata-fixture/payload mtime 1700000002",
    "set_inode_field /metadata-fixture/payload ctime 1700000003",
    "write /artifacts/metadata-malformed /metadata-fixture/malformed",
    "set_inode_field /metadata-fixture/malformed mode 040755"
) -join "`n"
[IO.File]::WriteAllText((Join-Path $output "metadata.commands"), $metadataCommands + "`n")
# Windows PowerShell 5 transforme les lignes stderr des programmes natifs en
# ErrorRecord. debugfs ecrit sa banniere/version sur stderr meme quand il
# reussit, ce qui devenait une erreur terminante avec ErrorActionPreference=Stop.
$previousErrorActionPreference = $ErrorActionPreference
$ErrorActionPreference = "Continue"
try {
    $imageSize = if ($ContentShellPath) {
        $payloadBytes = (Get-ChildItem -LiteralPath $output -File |
            Where-Object { $_.Name -eq "content_shell" -or $_.Name -match '^imagefile\d+$' } |
            Measure-Object -Property Length -Sum).Sum
        [long][Math]::Max(160MB, $payloadBytes + 96MB)
    } elseif ($V8SmokePath) { "160M" } else { "64M" }
    # Ext4 par defaut (journal, extents, metadata_csum). Les petites images
    # utilisent des blocs de 1 Kio, celles de content_shell des blocs de 4 Kio :
    # les deux tailles de bloc restent couvertes.
    $mkfsExt4 = if ($BlockSize) { "mkfs.ext4 -b $BlockSize" }
        elseif ($ContentShellPath) { "mkfs.ext4 -b 4096" } else { "mkfs.ext4" }
    # Les guillemets imbriques d'un argument `sh -c` sont alteres par le
    # passage d'arguments natifs selon la version de PowerShell : le script
    # de staging est donc ecrit dans le repertoire d'artefacts.
    [IO.File]::WriteAllText((Join-Path $output "stage-image.sh"), (@(
        'set -e',
        "truncate -s $imageSize /artifacts/test.disk",
        "$mkfsExt4 -q -F -d fs_root /artifacts/test.disk",
        'debugfs -w -R "rm /config/startup.sh" /artifacts/test.disk',
        'debugfs -w -R "write /artifacts/startup.sh /config/startup.sh" /artifacts/test.disk',
        'for name in wide-io-valid wide-io-output wide-io-invalid wide-io-incomplete fd-io-data fd-io-zero; do',
        '  debugfs -w -R "write /artifacts/$name /$name" /artifacts/test.disk',
        'done',
        'debugfs -w -f /artifacts/metadata.commands /artifacts/test.disk',
        $(if ($JournalReplayTest) { 'debugfs -w -R "write /dev/null /.ext4-replay-test" /artifacts/test.disk' } else { 'true' })
    ) -join "`n") + "`n")
    docker run --rm -v "${repo}:/root/env" -v "${output}:/artifacts" -w /root/env alos-build `
        sh /artifacts/stage-image.sh *> (Join-Path $output "image.log")
    $imageExitCode = $LASTEXITCODE
} finally {
    $ErrorActionPreference = $previousErrorActionPreference
}
if ($imageExitCode -ne 0) { throw "Creation image echouee : $output\image.log" }
foreach ($program in $basePrograms) {
    $name = $program.Name
    $previousErrorActionPreference = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        [IO.File]::WriteAllText((Join-Path $output "stage-$name.sh"), ((@(
            'set -e',
            "debugfs -w -R `"write /artifacts/$name /bin/$name`" /artifacts/test.disk",
            $(if ($V8SmokePath -and (Test-Path (Join-Path $output "snapshot_blob.bin"))) { "debugfs -w -R `"write /artifacts/snapshot_blob.bin /snapshot_blob.bin`" /artifacts/test.disk" } else { "true" }),
            $(if ($V8Script) { "debugfs -w -R `"write /artifacts/test.js /test.js`" /artifacts/test.disk" } else { "true" }),
            "debugfs -R `"dump /bin/$name /artifacts/verify-$name`" /artifacts/test.disk",
            "cmp /artifacts/$name /artifacts/verify-$name"
        ) + $imageFileCommands) -join "`n") + "`n")
        docker run --rm -v "${output}:/artifacts" alos-build sh "/artifacts/stage-$name.sh" `
            *> (Join-Path $output "$name-image.log")
        $stageExitCode = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $previousErrorActionPreference
    }
    if ($stageExitCode -ne 0) { throw "Staging smoke Base echoue : $name" }
    Remove-Item -LiteralPath (Join-Path $output "verify-$name")
}

$start = [Diagnostics.ProcessStartInfo]::new()
$start.FileName = $Qemu
$start.UseShellExecute = $false

# ProcessStartInfo.ArgumentList n'existe que sur les runtimes .NET modernes.
# Windows PowerShell 5.1 (.NET Framework) expose la propriete mais elle peut
# etre absente/null selon le runtime. Construire d'abord une liste neutre puis
# utiliser ArgumentList quand disponible, sinon .Arguments.
$qemuArguments = @(
    "-cdrom", (Join-Path $repo "alos.iso"),
    "-drive", "file=$(Join-Path $output 'test.disk'),format=raw,if=ide",
    "-m", "1024M", "-cpu", $Cpu, "-smp", [string]$Smp,
    "-netdev", "user,id=net0", "-device", "virtio-net-pci,netdev=net0",
    "-display", "none", "-serial", "file:$log", "-monitor", "none",
    "-no-reboot", "-no-shutdown"
)
switch ($Accel) {
    "whpx" { $qemuArguments += @("-accel", "whpx") }
    "auto" { $qemuArguments += @("-accel", "whpx", "-accel", "tcg") }
}
if ($GpuTest -or $V8Gpu -or $ContentShellPath) {
    $qemuArguments += @("-device", "virtio-gpu-pci,id=gpu0",
        "-qmp", "tcp:127.0.0.1:$QmpPort,server=on,wait=off")
}
if (($Fleet -or $StackProtectorOnly -or $hasNativeSmoke) -and -not $EntropyUnavailable) {
    $qemuArguments += @("-object", "rng-builtin,id=alos_rng", "-device",
        "virtio-rng-pci,rng=alos_rng,disable-modern=on")
}

if ($null -ne $start.ArgumentList) {
    foreach ($argument in $qemuArguments) {
        $start.ArgumentList.Add([string]$argument)
    }
} else {
    # Tous les arguments QEMU utilises ici sont sans guillemets embarques.
    # Les entourer systematiquement protege aussi les chemins contenant des espaces.
    $quotedArguments = foreach ($argument in $qemuArguments) {
        '"' + ([string]$argument).Replace('"', '\"') + '"'
    }
    $start.Arguments = $quotedArguments -join " "
}

$pollIntervalMs = if ($MeasureBoot) { 100 } else { 500 }
$bootClock = if ($MeasureBoot) { [Diagnostics.Stopwatch]::StartNew() } else { $null }
$process = [Diagnostics.Process]::Start($start)
try {
    $deadline = [DateTime]::UtcNow.AddSeconds($TimeoutSeconds)
    $complete = $false
    $text = ""
    while ([DateTime]::UtcNow -lt $deadline -and -not $process.HasExited) {
        Start-Sleep -Milliseconds $pollIntervalMs
        if (Test-Path $log) {
            $text = Read-Serial
            if ($MeasureBoot) {
                $now = $bootClock.ElapsedMilliseconds
                foreach ($marker in $bootPatterns.GetEnumerator()) {
                    if ($null -eq $bootEvents[$marker.Key] -and $text -match $marker.Value) {
                        $bootEvents[$marker.Key] = $now
                    }
                }
            }
            if ($text.Contains("vm-suite-complete") -and
                (-not $ContentShellPath -or
                 ($text -match "(?m)$contentPaintPattern" -and
                  (-not $MeasureBoot -or
                   ($null -ne $bootEvents.document_onload -and
                    $null -ne $bootEvents.load_peak_rss))))) {
                $complete = $true
                break
            }
            if ($ContentShellPath -and
                ($text -match '(?m)\[REAPER\][ \t]+content_shell(?:[ \t][^\r\n]*)?\r?$' -or
                 $text.Contains("[ELF] Failed to read segment data"))) {
                break
            }
            if ($text.Contains("KERNEL PANIC") -or $text.Contains("System halted.")) { break }
        }
    }
    if (-not $complete -and (-not $ContentShellPath -or $process.HasExited)) {
        throw "Suite incomplete : $log"
    }
    if ($V8Gpu -or $ContentShellPath) {
        # Programme natif qui presente sur virtio-gpu : verifier le scanout hote.
        $ppm = Join-Path $output "gpu.ppm"
        if ($ContentShellPath -and $complete) {
            Start-Sleep -Milliseconds 1000
        }
        $client = [Net.Sockets.TcpClient]::new("127.0.0.1", $QmpPort)
        try {
            $ns = $client.GetStream(); $qr = [IO.StreamReader]::new($ns); $qw = [IO.StreamWriter]::new($ns)
            function Invoke-Qmp2([string]$json) {
                $qw.WriteLine($json); $qw.Flush()
                while ($true) {
                    $line = $qr.ReadLine()
                    if ($null -eq $line) { throw "QMP ferme" }
                    if ($line -match '"return"' -or $line -match '"error"') { return $line }
                }
            }
            [void]$qr.ReadLine()
            [void](Invoke-Qmp2 '{"execute":"qmp_capabilities"}')
            $reply = Invoke-Qmp2 (@{ execute = "screendump"; arguments = @{ filename = $ppm; device = "gpu0"; head = 0 } } | ConvertTo-Json -Compress)
            if ($reply -match '"error"') { throw "screendump refuse : $reply" }
        } finally { $client.Dispose() }
        $wait = [DateTime]::UtcNow.AddSeconds(10)
        while (-not (Test-Path $ppm) -and [DateTime]::UtcNow -lt $wait) { Start-Sleep -Milliseconds 200 }
        Start-Sleep -Milliseconds 300
        $bytes = [IO.File]::ReadAllBytes($ppm)
        $head = [Text.Encoding]::ASCII.GetString($bytes, 0, [Math]::Min(32, $bytes.Length))
        if ($head -notmatch '^P6\s+(\d+)\s+(\d+)\s+255\s') { throw "PPM invalide : $ppm" }
        if ($ContentShellPath) {
            if (-not $complete -or
                -not $text.Contains("desktop-gpu-test: PASS launched") -or
                -not $text.Contains("gui: using virtio-gpu")) {
                if ($MeasureBoot) {
                    $missing = @($bootEvents.Keys | Where-Object { $null -eq $bootEvents[$_] })
                    if ($missing.Count) {
                        if (-not @($missing | Where-Object {
                            $_ -notin @("document_onload", "load_peak_rss")
                        }).Count) {
                            Write-BootTimings -AllowMissingOnload
                        }
                        throw "Mesure incomplete (marqueurs manquants: $($missing -join ', ')). Journal $log, capture $ppm"
                    }
                }
                throw "Affichage content_shell incomplet. Journal $log, capture $ppm"
            }
            Write-Host "content_shell : premier rendu observe et scanout capture dans $ppm"
            if ($MeasureBoot) { Write-BootTimings }
            return
        }
        $w = [int]$Matches[1]; $off = $Matches[0].Length
        function Get-Pixel2([int]$x, [int]$y) { $i = $off + ($y * $w + $x) * 3; return @($bytes[$i], $bytes[$i+1], $bytes[$i+2]) }
        # Bitmap Skia copie en (20,20) sur fond gris 0x303030.
        $gray = Get-Pixel2 5 5
        $blue = Get-Pixel2 (20 + 50) (20 + 40)
        $black = Get-Pixel2 (20 + 60) (20 + 140)
        $green = Get-Pixel2 (20 + 275) (20 + 160)
        "gpu: fond=$($gray -join ',') ; rect=$($blue -join ',') ; cercle=$($black -join ',') ; triangle=$($green -join ',')"
        if ($gray[0] -ne 0x30 -or $gray[1] -ne 0x30 -or $gray[2] -ne 0x30) { throw "Fond gris absent : $ppm" }
        if ($blue[0] -ne 0x20 -or $blue[1] -ne 0x40 -or $blue[2] -ne 0xE0) { throw "Rectangle Skia absent : $ppm" }
        if ($black[0] -ne 0 -or $black[1] -ne 0 -or $black[2] -ne 0) { throw "Cercle Skia absent : $ppm" }
        if ($green[0] -ne 0x10 -or $green[1] -ne 0xA0 -or $green[2] -ne 0x30) { throw "Triangle Skia absent : $ppm" }
    }
    if ($GpuTest) {
        $marker = if ($DesktopGpuTest) { "desktop-gpu-test: PASS" } else { "gpu-test: PASS" }
        if (-not $text.Contains($marker) -or $text.Contains("gpu-test: FAIL")) {
            throw "test GPU userland echoue : $log"
        }
        if ($DesktopGpuTest) {
            if (-not $text.Contains("gui: using virtio-gpu")) {
                throw "Le desktop n'utilise pas virtio-gpu : $log"
            }
            foreach ($font in @("Regular", "Semibold")) {
                if (-not $text.Contains("gui: GeomTech Sans $font 14px loaded")) {
                    throw "Police GeomTech Sans $font non chargee : $log"
                }
            }
        }
        $ppm = Join-Path $output "gpu.ppm"
        $client = [Net.Sockets.TcpClient]::new("127.0.0.1", $QmpPort)
        try {
            $ns = $client.GetStream(); $qr = [IO.StreamReader]::new($ns); $qw = [IO.StreamWriter]::new($ns)
            function Invoke-Qmp([string]$json) {
                $qw.WriteLine($json); $qw.Flush()
                while ($true) {
                    $line = $qr.ReadLine()
                    if ($null -eq $line) { throw "QMP ferme" }
                    if ($line -match '"return"' -or $line -match '"error"') { return $line }
                }
            }
            [void]$qr.ReadLine()
            [void](Invoke-Qmp '{"execute":"qmp_capabilities"}')
            $reply = Invoke-Qmp (@{ execute = "screendump"; arguments = @{ filename = $ppm; device = "gpu0"; head = 0 } } | ConvertTo-Json -Compress)
            if ($reply -match '"error"') { throw "screendump refuse : $reply" }
        } finally { $client.Dispose() }
        $wait = [DateTime]::UtcNow.AddSeconds(10)
        while (-not (Test-Path $ppm) -and [DateTime]::UtcNow -lt $wait) { Start-Sleep -Milliseconds 200 }
        Start-Sleep -Milliseconds 300
        $bytes = [IO.File]::ReadAllBytes($ppm)
        $head = [Text.Encoding]::ASCII.GetString($bytes, 0, [Math]::Min(32, $bytes.Length))
        if ($head -notmatch '^P6\s+(\d+)\s+(\d+)\s+255\s') { throw "PPM invalide : $ppm" }
        $w = [int]$Matches[1]; $h = [int]$Matches[2]; $off = $Matches[0].Length
        function Get-Pixel([int]$x, [int]$y) { $i = $off + ($y * $w + $x) * 3; return @($bytes[$i], $bytes[$i+1], $bytes[$i+2]) }
        if ($DesktopGpuTest) {
            # Bureau complet : degrade de fond, barre des taches, bouton de la
            # fenetre gui-demo (actif) et corps de fenetre.
            if ($w -le 700 -or $h -le 300) {
                throw "Resolution du desktop insuffisante : ${w}x${h} ($ppm)"
            }
            $work = $h - 42
            $mix = [int][Math]::Floor(100 * 255 / ($work - 1))
            $er = [int][Math]::Floor((0x10 * (255 - $mix) + 0x1A * $mix) / 255)
            $eg = [int][Math]::Floor((0x26 * (255 - $mix) + 0x4B * $mix) / 255)
            $eb = [int][Math]::Floor((0x3E * (255 - $mix) + 0x5A * $mix) / 255)
            $bg = Get-Pixel 20 100
            $bar = Get-Pixel 700 ($h - 4)
            $button = Get-Pixel 210 ($h - 26)
            $body = Get-Pixel 80 300
            "scanout ${w}x${h} ; fond=$($bg -join ',') (attendu $er,$eg,$eb) ; barre=$($bar -join ',') ; bouton=$($button -join ',') ; corps=$($body -join ',')"
            if ([Math]::Abs($bg[0]-$er) -gt 1 -or [Math]::Abs($bg[1]-$eg) -gt 1 -or [Math]::Abs($bg[2]-$eb) -gt 1) { throw "Fond du bureau incorrect : $ppm" }
            if ($bar[0] -ne 0x10 -or $bar[1] -ne 0x1C -or $bar[2] -ne 0x2C) { throw "Barre des taches absente : $ppm" }
            if ($button[0] -ne 0x28 -or $button[1] -ne 0x57 -or $button[2] -ne 0x6A) { throw "Bouton de fenetre absent (client non affiche) : $ppm" }
            if ($body[0] -ne 0xF4 -or $body[1] -ne 0xF7 -or $body[2] -ne 0xFA) { throw "Corps de fenetre gui-demo absent : $ppm" }
            # Zones de texte interieures, hors icone, bordures et soulignement :
            # les couleurs intermediaires attestent du rendu lisse des glyphes.
            function Count-GlyphPixels([int]$left, [int]$right, [int[]]$background) {
                $count = 0
                for ($y = $h - 29; $y -lt $h - 11; $y++) {
                    for ($x = $left; $x -lt $right; $x++) {
                        $pixel = Get-Pixel $x $y
                        if ($pixel[0] -gt $background[0] -and $pixel[0] -lt 0xF4 -and
                            $pixel[1] -gt $background[1] -and $pixel[1] -lt 0xF8 -and
                            $pixel[2] -gt $background[2] -and $pixel[2] -lt 0xFA) {
                            $count++
                        }
                    }
                }
                return $count
            }
            $regularPixels = Count-GlyphPixels 112 181 @(0x28, 0x57, 0x6A)
            $semiboldPixels = Count-GlyphPixels 34 76 @(0x22, 0x38, 0x4B)
            if ($regularPixels -lt 10 -or $semiboldPixels -lt 10) {
                throw "Texte GeomTech Regular/Semibold non lisse : $ppm"
            }
            "texte GeomTech : Regular=$regularPixels pixels lisses ; Semibold=$semiboldPixels pixels lisses"
            if ($DesktopInputTest) {
                $launcherBefore = Get-Pixel 20 ($h - 100)
                $client = [Net.Sockets.TcpClient]::new("127.0.0.1", $QmpPort)
                try {
                    $ns = $client.GetStream(); $qr = [IO.StreamReader]::new($ns); $qw = [IO.StreamWriter]::new($ns)
                    [void]$qr.ReadLine()
                    $reply = Invoke-Qmp '{"execute":"qmp_capabilities"}'
                    if ($reply -match '"error"') { throw "QMP indisponible : $reply" }
                    function Send-DesktopInput([object[]]$events) {
                        $reply = Invoke-Qmp (@{
                            execute = "input-send-event"; arguments = @{ events = $events }
                        } | ConvertTo-Json -Compress -Depth 10)
                        if ($reply -match '"error"') { throw "Entree QMP refusee : $reply" }
                        Start-Sleep -Milliseconds 80
                    }
                    function Move-DesktopMouse([string]$axis, [int]$distance) {
                        while ($distance -ne 0) {
                            $step = [Math]::Max(-100, [Math]::Min(100, $distance))
                            Send-DesktopInput @(@{ type = "rel"; data = @{ axis = $axis; value = $step } })
                            $distance -= $step
                        }
                    }
                    function Click-DesktopMouse {
                        Send-DesktopInput @(@{ type = "btn"; data = @{ button = "left"; down = $true } })
                        Send-DesktopInput @(@{ type = "btn"; data = @{ button = "left"; down = $false } })
                    }
                    Move-DesktopMouse "x" 40
                    Move-DesktopMouse "y" ($h - 20)
                    Click-DesktopMouse
                    Start-Sleep -Milliseconds 500
                    $launcherPpm = Join-Path $output "input-launcher.ppm"
                    $reply = Invoke-Qmp (@{ execute = "screendump"; arguments = @{
                        filename = $launcherPpm; device = "gpu0"; head = 0
                    } } | ConvertTo-Json -Compress)
                    if ($reply -match '"error"') { throw "Capture du lanceur refusee : $reply" }
                    $launcherBytes = [IO.File]::ReadAllBytes($launcherPpm)
                    if ($launcherBytes.Length -ne $bytes.Length) {
                        throw "Capture du lanceur invalide : $launcherPpm"
                    }
                    $index = $off + (($h - 100) * $w + 20) * 3
                    if ($launcherBytes[$index] -eq $launcherBefore[0] -and
                        $launcherBytes[$index + 1] -eq $launcherBefore[1] -and
                        $launcherBytes[$index + 2] -eq $launcherBefore[2]) {
                        throw "Le clic PS/2 n'a pas ouvert le lanceur : $launcherPpm"
                    }
                    Click-DesktopMouse
                    Move-DesktopMouse "x" 60
                    Move-DesktopMouse "y" (100 - ($h - 20))
                    Click-DesktopMouse
                    $reply = Invoke-Qmp '{"execute":"send-key","arguments":{"keys":[{"type":"qcode","data":"a"}]}}'
                    if ($reply -match '"error"') { throw "Touche QMP refusee : $reply" }
                    Start-Sleep -Milliseconds 500
                    $keyboardPpm = Join-Path $output "input-keyboard.ppm"
                    $reply = Invoke-Qmp (@{ execute = "screendump"; arguments = @{
                        filename = $keyboardPpm; device = "gpu0"; head = 0
                    } } | ConvertTo-Json -Compress)
                    if ($reply -match '"error"') { throw "Capture clavier refusee : $reply" }
                    $keyboardBytes = [IO.File]::ReadAllBytes($keyboardPpm)
                    if ($keyboardBytes.Length -ne $bytes.Length) {
                        throw "Capture clavier invalide : $keyboardPpm"
                    }
                    $index = $off + (80 * $w + 80) * 3
                    if ($keyboardBytes[$index] -ne 0 -or $keyboardBytes[$index + 1] -ne 27 -or
                        $keyboardBytes[$index + 2] -ne 169) {
                        throw "Touche PS/2 non transmise au client actif : $keyboardPpm"
                    }
                } finally { $client.Dispose() }
                "Entrees PS/2 souris et clavier PASS"
            }
            "ALOS desktop via virtio-gpu PASS : $ppm"
            return
        }
        $green = Get-Pixel 150 150
        $yellow = Get-Pixel 520 320
        $gx = [int][Math]::Floor(1000 * 255 / $w); $by = [int][Math]::Floor(700 * 255 / $h)
        $grad = Get-Pixel 1000 700
        "scanout ${w}x${h} ; vert=$($green -join ',') ; jaune=$($yellow -join ',') ; degrade=$($grad -join ',') (attendu 0,$gx,$by)"
        if ($green[0] -ne 0 -or $green[1] -ne 255 -or $green[2] -ne 0) { throw "Rectangle vert absent : $ppm" }
        if ($yellow[0] -ne 255 -or $yellow[1] -ne 255 -or $yellow[2] -ne 0) { throw "Carre jaune absent : $ppm" }
        if ($grad[0] -ne 0 -or [Math]::Abs($grad[1] - $gx) -gt 1 -or [Math]::Abs($grad[2] - $by) -gt 1) { throw "Degrade incorrect : $ppm" }
        "ALOS GPU userland PASS : $ppm"
        return
    }
    if (-not $StackProtectorOnly -and -not $BaseSmokeOnly -and -not $UnixSocketOnly -and
        -not $DnsOnly -and -not $MojoSmokePath) {
      foreach ($marker in @(
        "mmap-test: ALL PASS", "fork-test: PASS", "cow-test: ALL PASS",
        "exec-test: PASS after 40", "Compteur final", "smp-test: PASS", "Reply received, seq:", "net-info-test: PASS"
    )) {
        if (-not $text.Contains($marker)) { throw "Resultat manquant '$marker' : $log" }
    }
    if (-not $Runtime -and -not $text.Contains("ext4-test: PASS")) {
        throw "Resultat manquant 'ext4-test: PASS' : $log"
    }
    if ($text.Contains("ext4-test: FAIL")) { throw "Regression ext4 : $log" }
    if ($text.Contains("mmap-test: FAIL") -or $text.Contains("fork-test: FAIL") -or $text.Contains("cow-test: FAIL") -or $text.Contains("cow-test: child FAIL") -or $text.Contains("smp-test: FAIL") -or
        $text.Contains("exec-test: FAIL")) { throw "Regression detectee : $log" }
    }
    if ($Runtime) {
        foreach ($envMarker in @("uname-test: PASS", "env-test: PASS",
            "env-test: exec inherited constructor PASS", "env-test: exec empty PASS")) {
            if (-not $text.Contains($envMarker)) {
                throw "Resultat environnement manquant '$envMarker' : $log"
            }
        }
        if ($text.Contains("env-test: FAIL")) { throw "Regression environnement : $log" }
        Assert-WideConsoleBytes
        foreach ($marker in @("simd-context-test: PASS", "tls-test: PASS",
            "time-test: PASS", "strtod-test: PASS", "printf-test: PASS", "wide-format-test: PASS", "pthread-test: PASS", "pthread-rwlock-test: PASS", "semaphore-test: PASS", "rusage-test: PASS", "pthread-attr-test: PASS", "thread-id-test: PASS", "calendar-test: PASS", "libc-common-test: PASS", "libm-complete-test: PASS", "fd-io-test: PASS", "fs-metadata-test: PASS", "crt-cxx-test: PASS",
            "tls-cxx-test: PASS", "GLOBAL CTOR", "TLS CTOR",
            "TLS DTOR", "GLOBAL DTOR")) {
            if (-not $text.Contains($marker)) { throw "Resultat manquant '$marker' : $log" }
        }
        if ($text -match "(simd-context-test|tls-test|time-test|strtod-test|printf-test|wide-format-test|pthread-test|pthread-rwlock-test|semaphore-test|rusage-test|pthread-attr-test|thread-id-test|calendar-test|libc-common-test|libm-complete-test|fd-io-test|fs-metadata-test|crt-cxx-test): FAIL") {
            throw "Regression runtime : $log"
        }
        foreach ($expected in @(
            @{ Marker = "simd-context-test: PASS"; Count = 3 },
            @{ Marker = "tls-test: PASS"; Count = 3 },
            @{ Marker = "pthread-test: PASS"; Count = 2 }
        )) {
            if ([regex]::Matches($text, [regex]::Escape($expected.Marker)).Count -ne $expected.Count) {
                throw "Nombre de repetitions incorrect pour '$($expected.Marker)' : $log"
            }
        }
        foreach ($outputMarker in @(
            "libc-common-test: stdout[no-newline]stdout-end",
            "libc-common-test: stderr[bytes]stderr-end",
            "libc-common-test: perror-prefix: Invalid argument",
            "libc-common-test: atexit LIFO",
            "Numerical result out of range",
            "Input/output error"
        )) {
            if (-not $text.Contains($outputMarker)) {
                throw "Sortie libc manquante '$outputMarker' : $log"
            }
        }
        if ($text -notmatch '(?s)GLOBAL CTOR.*TLS CTOR.*MAIN.*TLS DTOR.*GLOBAL DTOR') {
            throw "Ordre des constructeurs/destructeurs incorrect : $log"
        }
    }
    if ($ComplexCpp) {
        if ([regex]::Matches($text, "complex-cpp-test: ALL PASS").Count -ne $ComplexRuns -or
            [regex]::Matches($text, "complex-cpp-test: GLOBAL DTOR PASS").Count -ne $ComplexRuns -or
            [regex]::Matches($text, "complex-cpp-test: atomic_ref fstream filesystem PASS").Count -ne $ComplexRuns -or
            $text.Contains("complex-cpp-test: FAIL")) {
            throw "Echec complex-cpp-test : $log"
        }
    }
        if ($Fleet -or $StackProtectorOnly) {
            if (-not $text.Contains("base-math-test: PASS") -or
                $text.Contains("base-math-test: FAIL")) {
                throw "Regression math Base : $log"
            }
            $protectorMarker = if ($EntropyUnavailable) {
                "stack-protector-driver: unavailable PASS"
            } else { "stack-protector-driver: PASS" }
            if (-not $text.Contains($protectorMarker) -or
                $text.Contains("stack-protector-driver: FAIL") -or
                $text.Contains("stack-protector-test: FAIL")) {
                throw "Regression stack protector : $log"
            }
            if ($EntropyUnavailable) {
                if (-not $text.Contains("stack-protector: secure guard unavailable") -or
                    $text.Contains("stack-protector-test: PASS")) {
                    throw "Guard non fail-closed : $log"
                }
            } elseif (-not $text.Contains("stack-protector-test: PASS") -or
                      -not $text.Contains("stack-protector: stack corruption detected")) {
                throw "Protection de pile non verifiee : $log"
            }
        }
        foreach ($program in $basePrograms) {
            if (-not $text.Contains($program.Marker)) {
                throw "Smoke natif Chromium Base incomplet : $($program.Name) : $log"
            }
        }
        if ($hasNativeSmoke -and $text -match "(?m)^(chromium-.*smoke|base-io-pump-smoke|nativeatomic-runtime-test|nativefile-comparison-test): FAIL\b") {
            throw "Smoke natif Chromium Base echoue : $log"
        }
        if ($Fleet) {
            $entropyMarker = if ($EntropyUnavailable) {
                "entropy-test: unavailable PASS"
            } else { "entropy-test: source/concurrent PASS" }
            foreach ($marker in @("posix-file-test: PASSED", "stdio-file-test: PASS", "positional-io-test: PASS", "path-match-test: PASS", "mincore-test: PASS", "system-info-test: PASS", "pipe-test: PASS", "lock-test: PASS",
                "socket-test: PASS", "udp-test: PASS", "inet-test: PASS", "epoll-test: PASS", "ipc-poll-test: PASS", "vector-io-test: PASS",
                "[shared-memory-test] PASS", "[resource-test] PASS", "native-compat-test PASS", "fs-attributes-test: PASS", "msync-test: PASS", "process-control-test: PASS", "path-ops-test: PASS", $entropyMarker)) {
                if (-not $text.Contains($marker)) { throw "Resultat fleet manquant '$marker' : $log" }
            }
            if ($text -match "(?m)^(posix-file-test|stdio-file-test|positional-io-test|path-match-test|mincore-test|system-info-test|pipe-test|socket-test|udp-test|inet-test|epoll-test|ipc-poll-test|entropy-test)(:| )\s*FAIL(?:ED)?\b") {
                throw "Regression fleet : $log"
            }
            if ($text -match "(?m)^(vector-io-test(:| )|fs-attributes-test: |msync-test: |process-control-test: |path-ops-test: |\[(shared-memory-test|resource-test)\] |native-compat-test )FAIL\b") {
                throw "Regression frontier : $log"
            }
        }
    $suite = if ($Runtime) { "runtime" } else { "VM" }
    if ($Fleet -and (-not $text.Contains("unix-socket-test: PASS") -or
        -not $text.Contains("int128-runtime-test: PASS") -or
        $text.Contains("unix-socket-test: FAIL") -or
        $text.Contains("int128-runtime-test: FAIL"))) {
        throw "New local transport/runtime regression : $log"
    }
    if ($MojoSmokePath) {
        $childMarker = if ($MojoBindings) {
            "chromium-mojo-bindings-smoke: child typed request PASS"
        } else { "chromium-mojo-smoke: child shared-handle PASS" }
        if (-not $text.Contains($childMarker)) {
            throw "Mojo child result missing : $log"
        }
    }
    if ($UnixSocketOnly -and (-not $text.Contains("unix-socket-test: PASS") -or
        $text.Contains("unix-socket-test: FAIL"))) {
        throw "Unix socket regression : $log"
    }
    if ($UnixSocketOnly -and (-not $text.Contains("int128-runtime-test: PASS") -or
        $text.Contains("int128-runtime-test: FAIL"))) {
        throw "Int128 compiler runtime regression : $log"
    }
    if ($DnsOnly -and (-not $text.Contains("inet-test: DNS PASS") -or
        -not $text.Contains("inet-test: PASS") -or
        $text.Contains("inet-test FAIL") -or
        -not $text.Contains("udp-test: DNS PASS") -or
        $text.Contains("udp-test FAIL"))) {
        throw "DNS/getaddrinfo regression : $log"
    }
    Write-Host "ALOS $suite suite PASS : $log"
} finally {
    try {
        if (-not $process.HasExited) {
            Stop-Process -Id $process.Id
            if (-not $process.WaitForExit(10000)) {
                throw "QEMU ne s'est pas arrete : PID $($process.Id)"
            }
        }
    } finally { $process.Dispose() }
}
# Coherence ext4 apres l'arret brutal de QEMU : rejeu du journal par
# e2fsck (format JBD2 produit par ALOS), puis verification complete en
# lecture seule. L'inode volontairement malforme de la fixture metadata
# (fichier regulier dont le mode annonce un repertoire) retrouve son mode
# d'origine avant la verification.
$previousErrorActionPreference = $ErrorActionPreference
$ErrorActionPreference = "Continue"
try {
    [IO.File]::WriteAllText((Join-Path $output "fsck.sh"), (@(
        'set -e',
        'cp /artifacts/test.disk /tmp/fsck.disk',
        'dumpe2fs -h /tmp/fsck.disk 2>/dev/null | grep -E "^(Filesystem features|Journal (features|sequence|start)):"',
        'e2fsck -E journal_only -y /tmp/fsck.disk',
        'debugfs -w -R "set_inode_field /metadata-fixture/malformed mode 0100644" /tmp/fsck.disk 2>/dev/null || true',
        'e2fsck -fn /tmp/fsck.disk'
    ) -join "`n") + "`n")
    docker run --rm -v "${output}:/artifacts" alos-build sh /artifacts/fsck.sh `
        *> (Join-Path $output "fsck.log")
    $fsckExitCode = $LASTEXITCODE
} finally {
    $ErrorActionPreference = $previousErrorActionPreference
}
if ($fsckExitCode -ne 0) { throw "e2fsck : volume ext4 incoherent : $outputsck.log" }
if ($JournalReplayTest -and (Get-Content (Join-Path $output "fsck.log") -Raw) -match "Journal start:\s+0\s") {
    throw "Test de rejeu : aucun journal a rejouer : $outputsck.log"
}
Write-Host "ALOS ext4 e2fsck PASS : $outputsck.log"
if ($Fleet) {
    # msync-test laisse un detenteur orphelin garder ces pages mmap sales
    # jusqu'a l'arret de QEMU : relues ici sur l'image, hors de tout cache,
    # elles n'ont pu etre ecrites que par msync/fsync d'un autre processus.
    $previousErrorActionPreference = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        [IO.File]::WriteAllText((Join-Path $output "dump-peer-mmap.sh"), (@(
            'set -e',
            'debugfs -R "dump /posix-test/msync-peer-disk /artifacts/msync-peer-disk" /artifacts/test.disk',
            'debugfs -R "dump /posix-test/fsync-peer-disk /artifacts/fsync-peer-disk" /artifacts/test.disk'
        ) -join "`n") + "`n")
        docker run --rm -v "${output}:/artifacts" alos-build sh /artifacts/dump-peer-mmap.sh `
            *> (Join-Path $output "dump-peer-mmap.log")
        $dumpExitCode = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $previousErrorActionPreference
    }
    foreach ($check in @(@("msync-peer-disk", 0x4d, 0x6d), @("fsync-peer-disk", 0x46, 0x66))) {
        $path = Join-Path $output $check[0]
        $bytes = if ($dumpExitCode -eq 0 -and (Test-Path $path)) { [IO.File]::ReadAllBytes($path) } else { @() }
        if ($bytes.Length -ne 4096 -or $bytes[0] -ne 0x61 -or $bytes[100] -ne $check[1] -or
            $bytes[4000] -ne $check[2]) {
            throw "Persistance mmap partagee interprocessus absente ($($check[0])) : $output"
        }
    }
    Write-Host "ALOS peer msync/fsync disk persistence PASS : $output"
}
