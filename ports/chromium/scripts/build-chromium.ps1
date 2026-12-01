param(
    [Parameter(Mandatory)][string]$ChromiumDirectory,
    [string]$LibcxxDirectory = (Join-Path $ChromiumDirectory "..\alos-libcxx-21"),
    [string]$GnDirectory = (Join-Path $ChromiumDirectory "..\gn-linux-amd64"),
    [string[]]$Targets = @("base:base"),
    [switch]$GenOnly,
    [switch]$NativeTests,
    [switch]$OzoneProbe,
    [switch]$MojoTests,
    [switch]$MojoBindings,
    [switch]$KeepGoing,
    [switch]$Rust,
    [switch]$V8Probe,
    [switch]$Skia,
    [switch]$Net,
    [switch]$Blink,
    [switch]$BlinkWindow,
    # 16 CPU / 16 Go cote Docker : -j 14 laisse de la marge a la RAM des liens.
    [int]$Jobs = 14,
    # 0 = pas d'infos de debug (compilation/liens beaucoup plus rapides, out/ ~5x
    # plus petit). Mettre 1 ou 2 pour deboguer avec gdb.
    [int]$SymbolLevel = 0,
    # Cache de compilation (ccache) sur le volume Docker alos-ccache.
    [switch]$Ccache
)
# gn gen out/alos puis ninja dans l'image alos-runtime. Les outils du build
# (gn, python, protoc...) sont Linux host ; les objets du toolchain par defaut
# //build/toolchain/alos:clang_x64 visent ALOS avec la libc et libc++ ALOS.
$ErrorActionPreference = "Stop"
if ($BlinkWindow) { $Blink = $true }
if ($OzoneProbe) { $NativeTests = $true }
if ($MojoBindings) { $MojoTests = $true }
# Sonde de compilation V8 ciblee (//v8:v8_libbase) dans out/alos-v8 : elle ne
# remplace pas le profil out/alos et ne construit ni ne lie le moteur complet.
if ($V8Probe -and $MojoBindings) { throw "-V8Probe et -MojoBindings utilisent des root targets distincts." }
if ($Blink -and ($V8Probe -or $MojoBindings -or $Rust -or $OzoneProbe -or $Skia -or $Net)) { throw "-Blink utilise un root target dedie." }
if ($Net -and ($V8Probe -or $MojoBindings -or $Rust -or $OzoneProbe -or $Skia)) { throw "-Net utilise un root target dedie." }
if ($Skia -and ($V8Probe -or $MojoBindings -or $Rust -or $OzoneProbe)) { throw "-Skia utilise un root target dedie." }
if ($Rust -and ($V8Probe -or $MojoBindings)) { throw "-Rust utilise un root target dedie." }
if ($V8Probe -and -not $PSBoundParameters.ContainsKey("Targets")) { $Targets = @("v8:v8_libbase") }
if ($BlinkWindow -and -not $PSBoundParameters.ContainsKey("Targets")) { $Targets = @("content/shell:content_shell") }
elseif ($Blink -and -not $PSBoundParameters.ContainsKey("Targets")) { $Targets = @("third_party/blink/renderer/platform/wtf:wtf") }
if ($Net -and -not $PSBoundParameters.ContainsKey("Targets")) { $Targets = @("alos_native/net:net_http_smoke") }
if ($Skia -and -not $PSBoundParameters.ContainsKey("Targets")) { $Targets = @("alos_native/skia:skia_raster_smoke") }
if ($Rust -and -not $PSBoundParameters.ContainsKey("Targets")) { $Targets = @("alos_rust:rust_smoke") }
$outDirectory = if ($Blink) { "out/alos-blink" } elseif ($Net) { "out/alos-net" } elseif ($Skia) { "out/alos-skia" } elseif ($V8Probe) { "out/alos-v8" } elseif ($Rust) { "out/alos-rust" } else { "out/alos" }
$rustEnabled = $Rust -or $OzoneProbe -or $Net -or $Blink
$repo = (Resolve-Path (Join-Path $PSScriptRoot "..\..\..")).Path
$src = (Resolve-Path $ChromiumDirectory).ProviderPath
# Mode ext4 : ChromiumDirectory est un volume Docker vu depuis Windows
# (\\wsl$\docker-desktop\mnt\docker-desktop-disk\data\docker\volumes\<nom>\_data).
# Les operations hote (git, copies de gabarits) passent par ce chemin UNC (peu de
# fichiers) ; les builds montent le volume natif, ainsi que les volumes
# alos-libcxx et alos-repo : les en-tetes lus sur un bind-mount NTFS coutent
# ~4,6 s par compilation (mesure), contre ~0,01 s sur ext4. Voir BUILD-SPEED.md.
$ext4Volume = $null
if ($src.Replace([string][char]92, '/') -match '^//wsl(\.localhost|\$)/docker-desktop/mnt/docker-desktop-disk/data/docker/volumes/([^/]+)/_data') {
    $ext4Volume = $Matches[2]
    $env:GIT_CONFIG_COUNT = "1"
    $env:GIT_CONFIG_KEY_0 = "safe.directory"
    $env:GIT_CONFIG_VALUE_0 = "*"
}
$revision = & git -C $src rev-parse HEAD
if ($LASTEXITCODE -ne 0 -or
    $revision.Trim() -ne "670b6f192f4668d2ac2c06bd77ec3e4eeda7d648") {
    throw "Chromium 140.0.7339.80 (670b6f192f4668d2ac2c06bd77ec3e4eeda7d648) est requis."
}
$libcxx = (Resolve-Path $LibcxxDirectory).Path
$gn = (Resolve-Path $GnDirectory).Path
$toolchainTemplate = Join-Path $repo "ports\chromium\build\alos-toolchain.gn"
$toolchainDirectory = Join-Path $src "build\toolchain\alos"
$toolchainDestination = Join-Path $toolchainDirectory "BUILD.gn"
if (Test-Path -LiteralPath $toolchainDestination) {
    $expected = [IO.File]::ReadAllText($toolchainTemplate).Replace("`r`n", "`n")
    $actual = [IO.File]::ReadAllText($toolchainDestination).Replace("`r`n", "`n")
    if ($actual -ne $expected) {
        $beforeLibm = $expected.Replace(
            '  extra_ldflags += " $alos_root/src/userland/libm/libm.a"' + "`n", "")
        if ($actual -ne $beforeLibm) {
            throw "Toolchain ALOS local divergent : $toolchainDestination"
        }
        Copy-Item -LiteralPath $toolchainTemplate -Destination $toolchainDestination
    }
} else {
    New-Item -ItemType Directory -Force $toolchainDirectory | Out-Null
    Copy-Item -LiteralPath $toolchainTemplate -Destination $toolchainDestination
}
foreach ($patchName in @(
    "chromium-140.0.7339.80-alos-clocks.patch",
    "chromium-140.0.7339.80-alos-cctz.patch",
    "chromium-140.0.7339.80-alos-raw-stack-diagnostics.patch",
    "chromium-alos-pa-native-stack-collector.patch",
    "chromium-alos-native-thread-platform.patch",
    "chromium-alos-native-thread-attributes.patch",
    "abseil-alos-static-elf-diagnostics.patch",
    "abseil-alos-thread-id.patch",
    "abseil-alos-thread-identity-no-signals.patch",
    "abseil-alos-native-mmap-allocator.patch",
    "chromium-alos-abseil-optional-signals.patch",
    "chromium-140.0.7339.80-alos-atomic-copy.patch",
    "chromium-140.0.7339.80-alos-file-comparison.patch",
    "chromium-alos-stack-trace-signal-types.patch",
    "chromium-alos-native-stack-diagnostics.patch",
    "chromium-alos-native-tests.patch",
    "base-message-pump-alos-dispatch.patch",
    "chromium-alos-system-memory.patch",
    "chromium-alos-native-resources.patch",
    "chromium-alos-native-shared-memory.patch",
    "chromium-alos-drive-info-capability.patch",
    "chromium-alos-native-malloc-metrics.patch",
    "chromium-alos-unix-credentials-capability.patch",
    "chromium-alos-process-title-groups.patch",
    "chromium-alos-shared-purge-capability.patch",
    "chromium-alos-disable-rust-logger.patch",
    "chromium-alos-skia-no-rust-bridge.patch",
    "chromium-alos-blink-rust-crash-gate.patch",
    "chromium-alos-headless-gl.patch",
    "chromium-alos-blink-wtf.patch",
    "chromium-alos-pa-getentropy.patch",
    "chromium-alos-ipc-long.patch",
    "chromium-alos-headless-ui.patch",
    "chromium-alos-headless-gpu.patch",
    "chromium-alos-browser-services.patch",
    "chromium-alos-sqlite-shim.patch",
    "chromium-alos-media-platform.patch",
    "chromium-alos-media-constraint-number.patch",
    "chromium-alos-blink-debug-urls.patch",
    "chromium-alos-blink-font-style.patch",
    "chromium-alos-blink-system-fonts.patch",
    "chromium-alos-blink-platform-smoke.patch",
    "chromium-alos-blink-core-smoke.patch",
    "chromium-alos-blink-navigator-platform.patch",
    "chromium-alos-libxslt-config.patch",
    "chromium-alos-core-link.patch",
    "chromium-alos-core-platform-defaults.patch",
    "chromium-alos-content-shell-assets.patch",
    "chromium-alos-content-shell-profile.patch",
    "chromium-alos-content-shell-wasm-traps.patch",
    "chromium-alos-content-shell-crash-client.patch",
    "chromium-alos-window-platform-link.patch",
    "chromium-alos-gfx-font-fallback.patch",
    "chromium-alos-content-base-link.patch",
    "chromium-alos-content-service-link.patch",
    "chromium-alos-content-optional-services-link.patch",
    "chromium-alos-native-event-observer.patch",
    "chromium-alos-content-native-services-link.patch",
    "chromium-alos-content-compiler-builtins.patch",
    "chromium-alos-gpu-control-list.patch",
    "chromium-alos-btm-in-memory.patch",
    "chromium-alos-compatible-profile-storage.patch",
    "chromium-alos-shell-navigation.patch",
    "chromium-alos-in-process-renderer-path.patch",
    "chromium-alos-optional-test-data-path.patch",
    "chromium-alos-gin-jit-reservation.patch",
    "chromium-alos-content-shell-paint-log.patch",
    "chromium-alos-content-shell-navigation-start.patch",
    "chromium-alos-content-shell-load-complete.patch",
    "chromium-alos-content-shell-peak-rss.patch",
    "chromium-alos-content-shell-runtime-only.patch",
    "chromium-alos-shell-platform-id.patch",
    "chromium-alos-shell-software-runtime.patch",
    "chromium-alos-download-type-policy.patch",
    "chromium-alos-desktop-policy.patch",
    "chromium-alos-content-shell-user-agent.patch",
    "chromium-alos-enterprise-platform.patch",
    "chromium-alos-content-native-compat.patch",
    "chromium-alos-autofill-field-include.patch",
    "chromium-alos-autofill-help-features.patch",
    "chromium-alos-content-process-signals.patch",
    "chromium-alos-disable-linux-zygote.patch",
    "chromium-alos-unchecked-alloc.patch",
    "chromium-alos-path-service.patch",
    "chromium-alos-readonly-file-mmap.patch",
    "chromium-alos-minizip.patch",
    "chromium-alos-devtools-cpu-throttle.patch",
    "chromium-alos-platform-gates.patch",
    "chromium-alos-skip-test-targets.patch",
    "chromium-alos-field-trial-key.patch",
    "chromium-alos-rust-target.patch",
    "chromium-alos-rust-host-tls.patch",
    "chromium-alos-cxxbridge-target-path.patch",
    "chromium-alos-net-trust-store.patch",
    "chromium-alos-runtime-platform-branches.patch"
)) {
    $patch = Join-Path $repo ("ports\chromium\patches\" + $patchName)
    # Les patchs historiques et le checkout ext4 peuvent avoir des fins de ligne differentes.
    & git -C $src apply --ignore-space-change --reverse --check $patch 2>$null
    if ($LASTEXITCODE -ne 0) {
        & git -C $src apply --ignore-space-change --check $patch 2>$null
        if ($LASTEXITCODE) { throw "Patch $patchName incompatible avec le checkout Chromium." }
        & git -C $src apply --ignore-space-change $patch
        if ($LASTEXITCODE) { throw "Application du patch $patchName echouee." }
    }
}
$dependencyPatches = @(
    @{ Path = "third_party\perfetto"; Patch = "perfetto-alos-thread-id.patch"; Strip = 1 },
    @{ Path = "third_party\perfetto"; Patch = "perfetto-alos-unsupported-regex.patch"; Strip = 1 },
    @{ Path = "third_party\perfetto"; Patch = "perfetto-alos-optional-signals.patch"; Strip = 3 },
    @{ Path = "third_party\perfetto"; Patch = "perfetto-alos-native-shared-memory.patch"; Strip = 1 },
    @{ Path = "third_party\perfetto"; Patch = "perfetto-alos-posix-platform.patch"; Strip = 1 },
    @{ Path = "third_party\icu"; Patch = "icu-alos-no-decimal-signals.patch"; Strip = 3 },
    @{ Path = "third_party\dawn"; Patch = "dawn-alos-common.patch"; Strip = 1 },
    @{ Path = "third_party\skia"; Patch = "skia-alos-features.patch"; Strip = 1 }
)
if ($BlinkWindow) {
    $dependencyPatches += @(
        @{ Path = "third_party\openscreen\src"; Patch = "openscreen-alos-scan-formats.patch"; Strip = 1 },
        @{ Path = "third_party\libaddressinput\src"; Patch = "libaddressinput-alos-time-difference.patch"; Strip = 1 }
    )
}
if ($Blink) {
    $dependencyPatches += @(
        @{ Path = "third_party\angle"; Patch = "angle-alos-posix-helpers.patch"; Strip = 1 },
        @{ Path = "third_party\dawn"; Patch = "dawn-alos-platform.patch"; Strip = 1 },
        @{ Path = "third_party\flac"; Patch = "flac-alos-file-metadata.patch"; Strip = 1 },
        @{ Path = "third_party\sqlite\src"; Patch = "sqlite-alos-ownership.patch"; Strip = 1 },
        @{ Path = "third_party\webrtc"; Patch = "webrtc-alos-thread-and-address-types.patch"; Strip = 1 },
        @{ Path = "third_party\webrtc"; Patch = "webrtc-alos-poll.patch"; Strip = 1 },
        @{ Path = "third_party\libwebm\source"; Patch = "libwebm-alos-uid.patch"; Strip = 1 },
        @{ Path = "third_party\farmhash\src"; Patch = "farmhash-alos-byte-order.patch"; Strip = 1 },
        @{ Path = "third_party\libsrtp"; Patch = "libsrtp-alos-benchmark-clock.patch"; Strip = 1 },
        @{ Path = "third_party\tflite\src"; Patch = "tflite-alos-cache-and-entropy.patch"; Strip = 1 }
    )
}
foreach ($dependency in $dependencyPatches) {
    $directory = Join-Path $src $dependency.Path
    $patch = Join-Path $repo ("ports\chromium\patches\" + $dependency.Patch)
    $strip = "-p$($dependency.Strip)"
    & git -C $directory apply $strip --reverse --check $patch 2>$null
    if ($LASTEXITCODE -ne 0) {
        & git -C $directory apply $strip --check $patch 2>$null
        if ($LASTEXITCODE) { throw "Patch $($dependency.Patch) incompatible avec $directory." }
        & git -C $directory apply $strip $patch
        if ($LASTEXITCODE) { throw "Application du patch $($dependency.Patch) echouee." }
    }
}
foreach ($library in @("libc++.a", "libc++abi.a")) {
    if (-not (Test-Path (Join-Path $libcxx "lib\$library"))) {
        throw "Bibliotheque ALOS absente : $library (voir build-libcxx.ps1)"
    }
    foreach ($name in @("message_pump_alos.h", "message_pump_alos.cc")) {
        $template = Join-Path $repo "ports\chromium\patches\templates\base\message_loop\$name"
        $destination = Join-Path $src "base\message_loop\$name"
        if (Test-Path -LiteralPath $destination) {
            $expected = [IO.File]::ReadAllText($template).Replace("`r`n", "`n")
            $actual = [IO.File]::ReadAllText($destination).Replace("`r`n", "`n")
            if ($actual -ne $expected) { throw "Source ALOS locale divergente : $destination" }
        } else {
            Copy-Item -LiteralPath $template -Destination $destination
        }
        foreach ($name in @("process_alos.cc", "launch_alos.cc", "kill_alos.cc")) {
            $template = Join-Path $repo "ports\chromium\patches\templates\base\process\$name"
            $destination = Join-Path $src "base\process\$name"
            if (Test-Path -LiteralPath $destination) {
                $expected = [IO.File]::ReadAllText($template).Replace("`r`n", "`n")
                $actual = [IO.File]::ReadAllText($destination).Replace("`r`n", "`n")
                if ($actual -ne $expected) { throw "Source processus ALOS divergente : $destination" }
            } else {
                Copy-Item -LiteralPath $template -Destination $destination
            }
        }
    }
}
$threadTemplate = Join-Path $repo "ports\chromium\patches\templates\base\threading\platform_thread_alos.cc"
$threadDestination = Join-Path $src "base\threading\platform_thread_alos.cc"
if (Test-Path -LiteralPath $threadDestination) {
    if ([IO.File]::ReadAllText($threadDestination).Replace("`r`n", "`n") -ne
        [IO.File]::ReadAllText($threadTemplate).Replace("`r`n", "`n")) {
        throw "Source thread ALOS divergente : $threadDestination"
    }
} else {
    Copy-Item -LiteralPath $threadTemplate -Destination $threadDestination
}
$args_gn = @(
    'target_os = "alos"', 'target_cpu = "x64"', 'is_debug = false',
    'is_component_build = false', 'use_sysroot = false',
    "enable_rust = " + $(if ($rustEnabled) { "true" } else { "false" }),
    "enable_rust_cxx = false",
    'enable_chromium_prelude = false', 'clang_use_chrome_plugins = false',
    'use_fuzztest_wrapper = false', 'use_llvm_libatomic = false',
    '# Pas d''interposition malloc : la libc ALOS reste l''allocateur global.',
    '# PartitionAlloc natif reste compile, sans les profils BRP/compression',
    '# qui dependent de son installation comme allocateur global.',
    'use_allocator_shim = false', 'use_partition_alloc = true',
    'use_partition_alloc_as_malloc = false',
    'enable_backup_ref_ptr_support = false',
    'enable_pointer_compression_support = false',
    '# Concerne uniquement la libc++ in-tree de Chromium : la cible ALOS',
    '# utilise la libc++ LLVM 21 bd809ffb ALOS du toolchain //build/toolchain/alos.',
    'use_custom_libcxx = false', 'use_custom_libcxx_for_host = false',
    '# Pas de Crashpad sous ALOS : configuration amont sans rapport de crash.',
    'use_crash_key_stubs = true',
    "symbol_level = $SymbolLevel", "blink_symbol_level = $SymbolLevel",
    "v8_symbol_level = $SymbolLevel"
) -join "`n"
if ($NativeTests) {
    $testDirectory = Join-Path $src "alos_native"
    New-Item -ItemType Directory -Force $testDirectory | Out-Null
    foreach ($name in @("BUILD.gn", "base-smoke.cc", "nativeatomic-runtime-test.cc",
        "nativefile-comparison-test.cc", "base-stack-trace-smoke.cc", "base-io-pump-smoke.cc",
        "base-process-smoke.cc", "base-discardable-capability-smoke.cc",
        "base-thread-smoke.cc", "base-elf-reader-smoke.cc",
        "ozone-interface-probe.cc")) {
        Copy-Item -LiteralPath (Join-Path $repo "ports\chromium\tests\$name") -Destination $testDirectory
    }
    if ($OzoneProbe) {
        $ozoneSource = Join-Path $repo "ports\chromium\ozone"
        $ozoneDestination = Join-Path $testDirectory "ozone"
        if (Test-Path -LiteralPath $ozoneDestination) {
            Remove-Item -LiteralPath $ozoneDestination -Recurse -Force
        }
        Copy-Item -LiteralPath $ozoneSource -Destination $ozoneDestination -Recurse
        $ozoneConfigDestination = Join-Path $src "alos_ozone"
        if (Test-Path -LiteralPath $ozoneConfigDestination) {
            Remove-Item -LiteralPath $ozoneConfigDestination -Recurse -Force
        }
        New-Item -ItemType Directory -Force $ozoneConfigDestination | Out-Null
        Copy-Item -LiteralPath (Join-Path $ozoneSource "ozone_extra.gni") `
            -Destination $ozoneConfigDestination
    }
    $args_gn += "`nalos_build_native_tests = true"
}
if ($OzoneProbe) {
    $args_gn += "`nuse_ozone = true"
    $args_gn += "`nalos_build_ozone_probe = true`nalos_ozone_probe_enabled = true"
    $args_gn += "`nozone_auto_platforms = false"
    $args_gn += "`nozone_extra_path = `"//alos_native/ozone/ozone_extra.gni`""
    $args_gn += "`nozone_platform = `"alos`""
    # Aucun pilote Vulkan sous ALOS : pas de chargeur libvulkan partage.
    $args_gn += "`nangle_shared_libvulkan = false"
    # Les outils hote Linux sont construits sans sysroot ; ALOS n'utilise
    # pas NSS, donc aucune toolchain ne doit exiger nss.pc.
    $args_gn += "`nuse_nss_certs = false"
    # Profil content_shell : pas de plateforme d'extensions Chrome.
    $args_gn += "`nenable_extensions = false"
    # Aucune pile d'impression ALOS ; l'outil hote ne doit pas exiger CUPS.
    $args_gn += "`nenable_printing = false"
    $args_gn += "`nuse_cups = false"
    $args_gn += "`nenable_pdf = false"
    $args_gn += "`nenable_av1_decoder = false"
    $args_gn += "`nv8_enable_temporal_support = false"
    $args_gn += "`nmedia_use_symphonia = false"
    $args_gn += "`nskia_use_fontconfig = false"
    # Bibliotheques systeme Linux absentes d'ALOS ; ces arguments sont
    # partages avec la toolchain hote, construite sans sysroot.
    foreach ($systemLibrary in @("use_xkbcommon", "use_glib", "use_udev",
            "use_dbus", "use_gio", "use_pangocairo", "use_gtk", "use_alsa",
            "use_pulseaudio", "use_vaapi", "rtc_use_pipewire", "use_qt")) {
        $args_gn += "`n$systemLibrary = false"
    }
    if ($Targets.Count -eq 1 -and $Targets[0] -eq "base:base") {
        $Targets = @("alos_native/ozone:ozone_interface_probe")
    }
}
if ($Rust) {
    $rustDirectory = Join-Path $src "alos_rust"
    New-Item -ItemType Directory -Force $rustDirectory | Out-Null
    foreach ($name in @("BUILD.gn", "rust-smoke.cc", "rust-smoke.rs")) {
        Copy-Item -LiteralPath (Join-Path $repo "ports\chromium\tests\rust\$name") `
            -Destination $rustDirectory
    }
}
if ($rustEnabled) {
    $args_gn += "`nremoved_rust_stdlib_libs = [ `"test`" ]"
}
if ($MojoTests) {
        $mojoPatch = Join-Path $repo "ports\chromium\patches\chromium-alos-mojo-unnamed-platform.patch"
        & git -C $src apply --reverse --check $mojoPatch 2>$null
        if ($LASTEXITCODE) {
            & git -C $src apply --check $mojoPatch
            if ($LASTEXITCODE) { throw "Patch Mojo ALOS incompatible." }
            & git -C $src apply $mojoPatch
            if ($LASTEXITCODE) { throw "Patch Mojo ALOS echoue." }
        }
        $source = Join-Path $repo "ports\chromium\patches\templates\mojo\named_platform_channel_alos.cc"
        $destination = Join-Path $src "mojo\public\cpp\platform\named_platform_channel_alos.cc"
        if ((Test-Path $destination) -and
            [IO.File]::ReadAllText($destination).Replace("`r`n", "`n") -ne
            [IO.File]::ReadAllText($source).Replace("`r`n", "`n")) {
            throw "Backend Mojo ALOS local divergent."
        }
        Copy-Item -LiteralPath $source -Destination $destination
        foreach ($entry in @(
            @{ Source = "mojo_buildflags.gni"; Destination = "mojo\public\cpp\bindings\mojo_buildflags.gni" },
            @{ Source = "buildflags.gn"; Destination = "mojo\public\cpp\bindings\buildflags\BUILD.gn" }
        )) {
            $source = Join-Path $repo "ports\chromium\patches\templates\mojo\$($entry.Source)"
            $destination = Join-Path $src $entry.Destination
            if ((Test-Path $destination) -and
                [IO.File]::ReadAllText($destination).Replace("`r`n", "`n") -ne
                [IO.File]::ReadAllText($source).Replace("`r`n", "`n")) {
                throw "Metadata Mojo locale divergente : $destination"
            }
            New-Item -ItemType Directory -Force (Split-Path $destination) | Out-Null
            Copy-Item -LiteralPath $source -Destination $destination
        }
        $directory = Join-Path $src "alos_mojo"
        New-Item -ItemType Directory -Force $directory | Out-Null
        foreach ($name in @("BUILD.gn", "mojo-ipcz-smoke.cc",
            "echo.mojom", "mojo-bindings-smoke.cc")) {
            Copy-Item -LiteralPath (Join-Path $repo "ports\chromium\tests\mojo\$name") `
                -Destination $directory
        }
        if (-not $MojoBindings) { $args_gn += "`nalos_build_mojo_tests = true" }
        $args_gn += "`nuse_blink = false"
        if ($MojoBindings) {
            $patch = Join-Path $repo "ports\chromium\patches\chromium-alos-mojom-cpp-only.patch"
            & git -C $src apply --reverse --check $patch 2>$null
            if ($LASTEXITCODE) {
                & git -C $src apply --check $patch
                if ($LASTEXITCODE) { throw "Patch bindings C++ incompatible." }
                & git -C $src apply $patch
                if ($LASTEXITCODE) { throw "Patch bindings C++ echoue." }
            }
            $args_gn += "`nalos_mojom_cpp_only = true"
            $args_gn += "`nalos_build_mojo_bindings = true"
        }
    }
if ($Skia) {
    # Skia amont autonome (//third_party/skia:skia) en raster CPU : voir
    # docs/chromium-port.md. Wuffs/libpng/jpeg/webp/freetype/harfbuzz/GPU sont
    # desactives (visibilite Chromium, sources absentes, hors perimetre).
    $skiaSource = Join-Path $repo "ports\chromium\skia"
    $skiaDestination = Join-Path $src "alos_native\skia"
    New-Item -ItemType Directory -Force $skiaDestination | Out-Null
    Copy-Item -Path (Join-Path $skiaSource "*") -Destination $skiaDestination -Force
    # Skia amont reference //third_party/freetype2 ; dans l'arbre Chromium le
    # FreeType vendored est //third_party/freetype : alias minimal.
    $freetypeShim = Join-Path $src "third_party\freetype2"
    New-Item -ItemType Directory -Force $freetypeShim | Out-Null
    Copy-Item -LiteralPath (Join-Path $skiaSource "freetype2-shim.gn") -Destination (Join-Path $freetypeShim "BUILD.gn") -Force
    $args_gn += "`nuse_crash_key_stubs = true`ntreat_warnings_as_errors = false`nskia_use_freetype = true"
    foreach ($skiaArg in @("skia_use_wuffs", "skia_use_libpng_decode", "skia_use_libpng_encode",
        "skia_use_libjpeg_turbo_decode", "skia_use_libjpeg_turbo_encode", "skia_use_libwebp_decode",
        "skia_use_libwebp_encode", "skia_use_libavif", "skia_use_libjxl_decode", "skia_use_dng_sdk",
        "skia_use_piex", "skia_use_harfbuzz", "skia_use_expat", "skia_use_icu",
        "skia_use_xps", "skia_enable_pdf", "skia_enable_skshaper", "skia_enable_skunicode",
        "skia_enable_gpu", "skia_use_gl", "skia_use_vulkan", "skia_use_dawn", "skia_use_metal",
        "skia_enable_tools")) {
        $args_gn += "`n$skiaArg = false"
    }
}
if ($V8Probe) {
    $v8 = Join-Path $src "v8"
    if ((git -C $v8 rev-parse HEAD 2>$null) -ne "fdb12b460f148895f6af2ff0e0d870ff8889f154") {
        throw "V8 14.0.365.4 absent : relancer fetch-chromium.ps1 -WithV8."
    }
    foreach ($v8Patch in @("v8-alos-os-detection.patch", "v8-alos-no-signals.patch", "v8-alos-platform.patch", "v8-alos-map-jit.patch", "v8-alos-shell.patch")) {
        $patch = Join-Path $repo "ports\chromium\patches\$v8Patch"
        & git -C $v8 apply --reverse --check $patch 2>$null
        if ($LASTEXITCODE) {
            & git -C $v8 apply --check $patch
            if ($LASTEXITCODE) { throw "Patch V8 $v8Patch incompatible." }
            & git -C $v8 apply $patch
            if ($LASTEXITCODE) { throw "Patch V8 $v8Patch echoue." }
        }
    }
    # Temporal depend de crates Rust ; Rust est absent du profil ALOS.
    $args_gn += "`nv8_enable_temporal_support = false"
}
if ($Net) {
    $netSource = Join-Path $repo "ports\chromium\net"
    $netDestination = Join-Path $src "alos_native\net"
    New-Item -ItemType Directory -Force $netDestination | Out-Null
    Copy-Item -Path (Join-Path $netSource "*") -Destination $netDestination -Force
}
if ($Net) {
    # //net:net : graphe GN resserre (docs/chromium-port.md) : pas de Blink/UI/
    # Ozone-defauts/nss/cups ; tests neutralises par chromium-alos-skip-test-targets.patch.
    $args_gn += "`nuse_blink = false`nuse_nss_certs = false`nuse_cups = false`nuse_kerberos = false`nenable_rust_cxx = true`nenable_chromium_prelude = true`nchrome_root_store_only = true"
    $args_gn += "`nenable_supervised_users = true`nuse_xkbcommon = false`nuse_glib = false`nuse_gbm = false"
    $args_gn += "`nuse_dbus = false`nuse_udev = false`nuse_libinput = false`nuse_pulseaudio = false`nuse_alsa = false"
    $args_gn += "`nuse_cras = false`nuse_vaapi = false`nuse_v4l2_codec = false`nuse_atk = false`nuse_gtk = false"
    $args_gn += "`nozone_auto_platforms = false`nozone_platform_x11 = false`nozone_platform_wayland = false`nozone_platform_drm = false"
    $args_gn += "`ntreat_warnings_as_errors = false`nv8_enable_temporal_support = false"
}
if ($Blink) {
    $blinkSource = Join-Path $repo "ports\chromium\blink"
    $blinkDestination = Join-Path $src "alos_native\blink"
    New-Item -ItemType Directory -Force $blinkDestination | Out-Null
    Copy-Item -Path (Join-Path $blinkSource "*") -Destination $blinkDestination -Force

    # Blink/content : meme base que -Net avec use_blink=true ; extensions, plugins,
    # impression, webrtc, media/ffmpeg/vpx/dav1d, WebGPU et fontconfig coupes ;
    # Ozone logiciel : headless ou fenetres libgui, sans EGL/Vulkan.
    $args_gn += "`nuse_blink = true`nuse_nss_certs = false`nuse_cups = false`nuse_kerberos = false"
    $args_gn += "`nenable_rust_cxx = true`nenable_chromium_prelude = true`nchrome_root_store_only = true"
    $args_gn += "`nenable_supervised_users = true`nuse_xkbcommon = false`nuse_glib = false`nuse_gbm = false"
    $args_gn += "`nuse_dbus = false`nuse_udev = false`nuse_libinput = false`nuse_pulseaudio = false`nuse_alsa = false"
    $args_gn += "`nuse_cras = false`nuse_vaapi = false`nuse_v4l2_codec = false`nuse_atk = false`nuse_gtk = false"
    $args_gn += "`nozone_auto_platforms = false`nozone_platform_x11 = false`nozone_platform_wayland = false`nozone_platform_drm = false"
    $args_gn += "`nuse_ozone = true`nuse_aura = true`nozone_platform = `"headless`"`nozone_platform_headless = true"
    if ($BlinkWindow) {
        # Le snapshot V8 general reste actif. Blink construit les contextes JS
        # a l'execution, sans un second build Blink pour la toolchain hote.
        $args_gn += "`nuse_v8_context_snapshot = false"
        $args_gn += "`nuse_dawn = false`nbuild_dawn_tests = false"
        $args_gn += "`ndawn_use_swiftshader = false`ndawn_enable_vulkan = false"
        $ozoneSource = Join-Path $repo "ports\chromium\ozone"
        $ozoneDestination = Join-Path $src "alos_native\ozone"
        New-Item -ItemType Directory -Force $ozoneDestination | Out-Null
        Copy-Item -Path (Join-Path $ozoneSource "*") -Destination $ozoneDestination -Force
        $args_gn += "`nozone_extra_path = `"//alos_native/ozone/ozone_extra.gni`""
    } else {
        $args_gn += "`nozone_extra_path = `"//alos_native/blink/ozone_extra.gni`""
    }
    $args_gn += "`nenable_vulkan = false`nenable_swiftshader = false`nenable_swiftshader_vulkan = false`nangle_shared_libvulkan = false"
    $args_gn += "`nenable_extensions = false`nenable_extensions_core = false`nenable_plugins = false`nenable_pdf = false"
    $args_gn += "`nenable_printing = false`nenable_print_preview = false`nenable_webrtc = false"
    $args_gn += "`nenable_remoting = false`nenable_reporting = false`nuse_pangocairo = false`nuse_fontconfig = false"
    $args_gn += "`nmedia_use_ffmpeg = false`nmedia_use_libvpx = false`nenable_libaom = false`nenable_dav1d_decoder = false"
    $args_gn += "`nproprietary_codecs = false`nenable_ffmpeg_video_decoders = false`nenable_openh264 = false`nenable_webgpu = false"
    $args_gn += "`ndisable_fieldtrial_testing_config = true`nskia_use_dawn = false"
    $args_gn += "`ntreat_warnings_as_errors = false`nv8_enable_temporal_support = false"
}
if ($Ccache) { $args_gn += "`ncc_wrapper = `"ccache`"" }
New-Item -ItemType Directory -Force (Join-Path $src $outDirectory) | Out-Null
[IO.File]::WriteAllText((Join-Path $src "$outDirectory/args.gn"), "$args_gn`n")
$dockerImage = "alos-runtime"
$ccacheMounts = @()
if ($Ccache) {
    # Image derivee avec ccache (construite une fois) + volume persistant.
    $dockerImage = "alos-runtime-ccache"
    & docker image inspect $dockerImage *> $null
    if ($LASTEXITCODE) {
        & docker build -t $dockerImage -f (Join-Path $repo "ports\chromium\build\Dockerfile.ccache") $repo
        if ($LASTEXITCODE) { throw "Construction de l'image $dockerImage echouee." }
    }
    $ccacheMounts = @("-v", "alos-ccache:/ccache", "-e", "CCACHE_DIR=/ccache",
        "-e", "CCACHE_BASEDIR=/chromium", "-e", "CCACHE_MAXSIZE=30G",
        "-e", "CCACHE_SLOPPINESS=time_macros,include_file_mtime,include_file_ctime,pch_defines")
}
$srcMount = "${src}:/chromium"
$libcxxMount = "${libcxx}:/libcxx:ro"
$repoMount = "${repo}:/alos:ro"
if ($ext4Volume) {
    $srcMount = "${ext4Volume}:/chromium"
    $libcxxMount = "alos-libcxx:/libcxx:ro"
    $repoMount = "alos-repo:/alos:ro"
    foreach ($volume in @("alos-libcxx", "alos-repo")) { & docker volume create $volume | Out-Null }
    # libc++ ALOS : copie unique (contenu statique) du dossier hote vers le volume.
    & docker run --rm -v "alos-libcxx:/d" alos-runtime sh -c "test -e /d/lib/libc++.a"
    if ($LASTEXITCODE) {
        & docker run --rm -v "${libcxx}:/s:ro" -v "alos-libcxx:/d" alos-runtime sh -c "cp -a /s/. /d/"
        if ($LASTEXITCODE) { throw "Copie de libc++ vers le volume alos-libcxx echouee." }
    }
    # Synchroniser vers alos-repo les fichiers lus par le build et le linker.
    & docker run --rm -v "${repo}:/s:ro" -v "alos-repo:/d" alos-runtime sh -c `
        "cd /s && tar cf - src/include src/userland/libc src/userland/libm src/userland/libgui src/userland/linker.ld ports/chromium | (cd /d && tar xf -)"
    if ($LASTEXITCODE) { throw "Synchronisation du depot ALOS vers alos-repo echouee." }
    if ($Blink -and -not $GenOnly) {
        # L'archive et les objets suivis par Git peuvent etre plus anciens que les sources.
        & docker run --rm -v "alos-repo:/alos" -w /alos alos-runtime make -B -s -j "$Jobs" -C src/userland/libc
        if ($LASTEXITCODE) { throw "Reconstruction de la libc ALOS pour Blink echouee." }
    }
}
$mounts = @("run", "--rm", "-v", $srcMount, "-v", "${gn}:/gn:ro",
            "-v", $libcxxMount, "-v", $repoMount) + $ccacheMounts + @(
            "-w", "/chromium", $dockerImage)
if ($BlinkWindow) {
    # Le checkout partiel ne lance pas les hooks gclient declares dans DEPS.
    $browserHooks = @'
git config --global --add safe.directory /chromium
git config --global --add safe.directory /chromium/third_party/skia
python3 build/util/lastchange.py -m GPU_LISTS_VERSION --revision-id-only --header gpu/config/gpu_lists_version.h
python3 build/util/lastchange.py -m SKIA_COMMIT_HASH -s third_party/skia --header skia/ext/skia_commit_hash.h

# WebAudio needs two System V x86-64 Clang builtins. Extract only self-contained
# objects from the pinned toolchain, with no host CRT or libc dependency.
llvm_bin=third_party/llvm-build/Release+Asserts/bin
runtime=$("$llvm_bin/clang" --target=x86_64-unknown-linux-gnu --rtlib=compiler-rt --print-libgcc-file-name)
mkdir -p alos_native
work=$(mktemp -d alos_native/.compiler-rt.XXXXXX)
trap 'rm -rf -- "$work"' EXIT
for member in muldc3.c.o divdc3.c.o; do
    "$llvm_bin/llvm-ar" p "$runtime" "$member" > "$work/$member"
    undefined=$("$llvm_bin/llvm-nm" --undefined-only "$work/$member")
    if [ -n "$undefined" ]; then
        echo "Unexpected dependency in $member: $undefined" >&2
        exit 1
    fi
done
"$llvm_bin/llvm-ar" rcs "$work/builtins.a" "$work/muldc3.c.o" "$work/divdc3.c.o"
if ! cmp -s "$work/builtins.a" alos_native/alos_compiler_rt.a; then
    mv "$work/builtins.a" alos_native/alos_compiler_rt.a
fi
'@
    & docker @mounts sh -ec ($browserHooks -replace "`r", "")
    if ($LASTEXITCODE) { throw "Preparation de content_shell echouee (revisions GPU/Skia ou builtins Clang)." }
}
$generate = @("/gn/gn", "gen", $outDirectory)
if ($MojoBindings) {
    $generate += "--root-target=//alos_mojo:mojo_bindings_smoke"
}
if ($V8Probe) { $generate += "--root-target=//v8:v8_libbase" }
if ($Skia) { $generate += "--root-target=//alos_native/skia:skia_raster_smoke" }
if ($Net) { $generate += "--root-target=//alos_native/net:net_http_smoke" }
if ($Blink) { $generate += "--root-target=//$($Targets[0] -replace '^//')" }
if ($OzoneProbe) { $generate += "--root-target=//alos_native/ozone:ozone_interface_probe" }
if ($Rust) { $generate += "--root-target=//alos_rust:rust_smoke" }
& docker @mounts @generate
if ($LASTEXITCODE) { throw "gn gen $outDirectory echoue." }
if ($GenOnly) { return }
$ninja = @("ninja", "-C", $outDirectory, "-j", "$Jobs")
if ($KeepGoing) { $ninja += @("-k", "0") }
& docker @mounts @ninja @Targets
if ($LASTEXITCODE) { throw "ninja $Targets echoue." }
