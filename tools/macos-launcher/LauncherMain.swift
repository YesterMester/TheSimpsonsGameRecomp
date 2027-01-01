import AppKit
import SwiftUI
import UniformTypeIdentifiers

// MARK: - Launcher State & All Recomp Settings

@MainActor
final class LauncherModel: ObservableObject {
    @Published var gameDataInstalled = false
    @Published var isExtracting = false
    @Published var isRunningGame = false
    @Published var statusText = "Ready"
    @Published var logLines: [String] = []
    @Published var isDropTargeted = false

    // Display
    @Published var frameRate: String = "30"
    @Published var menuFrameRate: String = "30"
    @Published var resolution: String = ""
    @Published var fullscreen: Bool = true
    @Published var aspectRatio: String = "auto"
    @Published var visualStyle: String = "cartoon"
    @Published var vsync: Bool = true
    @Published var presentLetterbox: Bool = true

    // Graphics & 2K/4K Performance
    @Published var renderer: String = "native"
    @Published var resolutionScale: String = "1"
    @Published var swapPostEffect: String = "fxaa"
    @Published var presentEffect: String = "bilinear"
    @Published var casSharpness: Double = 0.0
    @Published var fsrSharpnessReduction: Double = 0.2
    @Published var anisotropicOverride: String = "-1"
    @Published var native2xMsaa: Bool = true
    @Published var nativeGpuCalls: Bool = true
    @Published var nativeResolveBufferMb: String = "256"

    // Characters & Colour
    @Published var characterTessellation: String = "off"
    @Published var inkOutlines: String = "original"
    @Published var inkOutlineStrength: Double = 1.0
    @Published var eyeShading: String = "clean"
    @Published var colorSaturation: Double = 1.0
    @Published var colorVibrance: Double = 0.0
    @Published var colorContrast: Double = 1.0
    @Published var colorBrightness: Double = 0.0

    // Audio
    @Published var audioMute: Bool = false
    @Published var audioMaxQFrames: String = "8"
    @Published var audioDialogueLevel: Double = 1.0
    @Published var subtitles: Bool = false

    // Input & Game
    @Published var playerMode: String = "1"
    @Published var mnkMode: Bool = true
    @Published var mnkSensitivity: Double = 1.0
    @Published var mnkInvertY: Bool = false
    @Published var nativeButtonPrompts: Bool = true
    @Published var skipIntro: Bool = true
    @Published var cutsceneSkip: Bool = true
    @Published var cheatsEnabled: Bool = true
    @Published var physicsStep: String = "steady"

    let appSupportDir: URL
    let gameDataDir: URL
    let configFile: URL
    let bundleMacOSDir: URL
    let bundleFrameworksDir: URL
    let bundleResourcesDir: URL

    private var gameProcess: Process?
    private var isLoadingConfig = false

    init() {
        let fm = FileManager.default
        let support = fm.urls(for: .applicationSupportDirectory, in: .userDomainMask).first!
        self.appSupportDir = support.appendingPathComponent("simpsons", isDirectory: true)
        self.gameDataDir = appSupportDir.appendingPathComponent("game_data", isDirectory: true)
        self.configFile = appSupportDir.appendingPathComponent("simpsons.toml")
        self.bundleMacOSDir = Bundle.main.bundleURL.appendingPathComponent("Contents/MacOS", isDirectory: true)
        self.bundleFrameworksDir = Bundle.main.bundleURL.appendingPathComponent("Contents/Frameworks", isDirectory: true)
        self.bundleResourcesDir = Bundle.main.bundleURL.appendingPathComponent("Contents/Resources", isDirectory: true)

        try? fm.createDirectory(at: appSupportDir, withIntermediateDirectories: true)
        ensureConfigExists()
        loadConfig()
        refreshGameDataStatus()
    }

    func activeGameDataDir() -> URL? {
        let fm = FileManager.default
        if fm.fileExists(atPath: gameDataDir.appendingPathComponent("default.xex").path) {
            return gameDataDir
        }
        let sibling = Bundle.main.bundleURL.deletingLastPathComponent().appendingPathComponent("game_data", isDirectory: true)
        if fm.fileExists(atPath: sibling.appendingPathComponent("default.xex").path) {
            return sibling
        }
        return nil
    }

    func refreshGameDataStatus() {
        if let dir = activeGameDataDir() {
            gameDataInstalled = true
            statusText = "Game installed and ready to play (\(dir.lastPathComponent))"
        } else {
            gameDataInstalled = false
            statusText = "Drop your Xbox 360 ISO (.iso) below to install the game"
        }
    }

    private func ensureConfigExists() {
        let fm = FileManager.default
        if !fm.fileExists(atPath: configFile.path) {
            let template = bundleResourcesDir.appendingPathComponent("simpsons.toml")
            if fm.fileExists(atPath: template.path) {
                try? fm.copyItem(at: template, to: configFile)
            } else {
                saveConfig()
            }
        }
    }

    func loadConfig() {
        isLoadingConfig = true
        defer { isLoadingConfig = false }
        guard let text = try? String(contentsOf: configFile, encoding: .utf8) else { return }
        for rawLine in text.components(separatedBy: .newlines) {
            let line = rawLine.trimmingCharacters(in: .whitespaces)
            if line.isEmpty || line.hasPrefix("#") { continue }
            let parts = line.split(separator: "=", maxSplits: 1).map { $0.trimmingCharacters(in: .whitespaces) }
            guard parts.count == 2 else { continue }
            let key = parts[0]
            let val = parts[1].trimmingCharacters(in: CharacterSet(charactersIn: "\""))
            switch key {
            case "frame_rate": frameRate = val
            case "menu_frame_rate": menuFrameRate = val
            case "resolution": resolution = val
            case "fullscreen": fullscreen = (val == "true")
            case "present_aspect_ratio": aspectRatio = val
            case "visual_style": visualStyle = val
            case "vsync": vsync = (val == "true")
            case "present_letterbox": presentLetterbox = (val == "true")
            case "render_target_path_vulkan": renderer = ["fsi", "experimental"].contains(val) ? val : "native"
            case "resolution_scale", "draw_resolution_scale_x": resolutionScale = val
            case "swap_post_effect": swapPostEffect = val
            case "present_effect": presentEffect = val
            case "present_cas_additional_sharpness": casSharpness = Double(val) ?? casSharpness
            case "present_fsr_sharpness_reduction": fsrSharpnessReduction = Double(val) ?? fsrSharpnessReduction
            case "anisotropic_override": anisotropicOverride = val
            case "native_2x_msaa": native2xMsaa = (val == "true")
            case "native_gpu_calls": nativeGpuCalls = (val == "true")
            case "native_resolve_buffer_mb": nativeResolveBufferMb = val
            case "character_tessellation": characterTessellation = val
            case "ink_outlines": inkOutlines = val
            case "ink_outline_strength": inkOutlineStrength = Double(val) ?? inkOutlineStrength
            case "eye_shading": eyeShading = val
            case "color_saturation": colorSaturation = Double(val) ?? colorSaturation
            case "color_vibrance": colorVibrance = Double(val) ?? colorVibrance
            case "color_contrast": colorContrast = Double(val) ?? colorContrast
            case "color_brightness": colorBrightness = Double(val) ?? colorBrightness
            case "audio_mute": audioMute = (val == "true")
            case "audio_maxqframes": audioMaxQFrames = val
            case "audio_dialogue_level": audioDialogueLevel = Double(val) ?? audioDialogueLevel
            case "subtitles": subtitles = (val == "true")
            case "player2_device": playerMode = (val == "none" ? "1" : "2")
            case "mnk_mode": mnkMode = (val == "true")
            case "mnk_sensitivity": mnkSensitivity = Double(val) ?? mnkSensitivity
            case "mnk_invert_y": mnkInvertY = (val == "true")
            case "native_button_prompts": nativeButtonPrompts = (val == "true")
            case "skip_intro": skipIntro = (val == "true")
            case "cutscene_skip": cutsceneSkip = (val == "true")
            case "cheats": cheatsEnabled = (val == "true")
            case "physics_step": physicsStep = val
            default: break
            }
        }
    }

    func saveConfig() {
        guard !isLoadingConfig else { return }
        var lines = (try? String(contentsOf: configFile, encoding: .utf8))?.components(separatedBy: .newlines) ?? []
        let allowTearing = vsync ? "false" : "true"
        let updates: [(String, String)] = [
            ("frame_rate", frameRate),
            ("menu_frame_rate", menuFrameRate),
            ("resolution", "\"\(resolution)\""),
            ("fullscreen", fullscreen ? "true" : "false"),
            ("present_aspect_ratio", "\"\(aspectRatio)\""),
            ("visual_style", "\"\(visualStyle)\""),
            ("vsync", vsync ? "true" : "false"),
            ("vulkan_allow_present_mode_immediate", allowTearing),
            ("vulkan_allow_present_mode_fifo_relaxed", allowTearing),
            ("present_letterbox", presentLetterbox ? "true" : "false"),
            ("render_target_path_vulkan", "\"\(renderer)\""),
            ("resolution_scale", resolutionScale),
            ("draw_resolution_scale_x", resolutionScale),
            ("draw_resolution_scale_y", resolutionScale),
            ("swap_post_effect", "\"\(swapPostEffect)\""),
            ("present_effect", "\"\(presentEffect)\""),
            ("present_cas_additional_sharpness", String(format: "%.2f", casSharpness)),
            ("present_fsr_sharpness_reduction", String(format: "%.2f", fsrSharpnessReduction)),
            ("anisotropic_override", anisotropicOverride),
            ("native_2x_msaa", native2xMsaa ? "true" : "false"),
            ("native_gpu_calls", nativeGpuCalls ? "true" : "false"),
            ("native_resolve_buffer_mb", nativeResolveBufferMb),
            ("character_tessellation", "\"\(characterTessellation)\""),
            ("ink_outlines", "\"\(inkOutlines)\""),
            ("ink_outline_strength", String(format: "%.2f", inkOutlineStrength)),
            ("eye_shading", "\"\(eyeShading)\""),
            ("color_saturation", String(format: "%.2f", colorSaturation)),
            ("color_vibrance", String(format: "%.2f", colorVibrance)),
            ("color_contrast", String(format: "%.2f", colorContrast)),
            ("color_brightness", String(format: "%.3f", colorBrightness)),
            ("audio_mute", audioMute ? "true" : "false"),
            ("audio_maxqframes", audioMaxQFrames),
            ("audio_dialogue_level", String(format: "%.2f", audioDialogueLevel)),
            ("subtitles", subtitles ? "true" : "false"),
            ("player1_device", "\"auto\""),
            ("player2_device", playerMode == "2" ? "\"auto\"" : "\"none\""),
            ("player3_device", "\"none\""),
            ("player4_device", "\"none\""),
            ("mnk_mode", mnkMode ? "true" : "false"),
            ("mnk_sensitivity", String(format: "%.2f", mnkSensitivity)),
            ("mnk_invert_y", mnkInvertY ? "true" : "false"),
            ("native_button_prompts", nativeButtonPrompts ? "true" : "false"),
            ("skip_intro", skipIntro ? "true" : "false"),
            ("cutscene_skip", cutsceneSkip ? "true" : "false"),
            ("cheats", cheatsEnabled ? "true" : "false"),
            ("physics_step", "\"\(physicsStep)\""),
        ]
        for (key, formattedVal) in updates {
            var replaced = false
            for i in lines.indices {
                let trimmed = lines[i].trimmingCharacters(in: .whitespaces)
                if trimmed.hasPrefix(key + " ") || trimmed.hasPrefix(key + "=") {
                    lines[i] = "\(key) = \(formattedVal)"
                    replaced = true
                    break
                }
            }
            if !replaced {
                lines.append("\(key) = \(formattedVal)")
            }
        }
        let out = lines.joined(separator: "\n") + "\n"
        try? out.write(to: configFile, atomically: true, encoding: .utf8)
    }

    // One-click Performance Presets tuned for Apple Silicon Metal
    func applyPreset(_ preset: String) {
        isLoadingConfig = true
        switch preset {
        case "30fps":
            frameRate = "30"; menuFrameRate = "30"; resolution = ""; resolutionScale = "1"
            swapPostEffect = "fxaa"; presentEffect = "bilinear"; native2xMsaa = true
            anisotropicOverride = "-1"; nativeResolveBufferMb = "256"; vsync = true
            statusText = "Applied preset: 30 FPS Classic"
        case "2k_perf":
            frameRate = "60"; menuFrameRate = "30"; resolution = "1440p"; resolutionScale = "2"
            swapPostEffect = "none"; presentEffect = "fsr"; fsrSharpnessReduction = 0.2
            native2xMsaa = false; anisotropicOverride = "4"; nativeResolveBufferMb = "256"; vsync = true
            statusText = "Applied preset: 2K (1440p) High-FPS Performance"
        case "4k_perf":
            frameRate = "60"; menuFrameRate = "30"; resolution = "4k"; resolutionScale = "3"
            swapPostEffect = "none"; presentEffect = "fsr"; fsrSharpnessReduction = 0.15
            native2xMsaa = false; anisotropicOverride = "4"; nativeResolveBufferMb = "512"; vsync = true
            statusText = "Applied preset: 4K (2160p) High-FPS Performance"
        default: // "balanced"
            frameRate = "60"; menuFrameRate = "30"; resolution = "1080p"; resolutionScale = "2"
            swapPostEffect = "none"; presentEffect = "cas"; casSharpness = 0.35
            native2xMsaa = false; anisotropicOverride = "4"; nativeResolveBufferMb = "256"; vsync = true
            statusText = "Applied preset: Balanced 60 FPS (2x + CAS)"
        }
        isLoadingConfig = false
        saveConfig()
    }

    func applyVisualStyle(_ style: String) {
        isLoadingConfig = true
        visualStyle = style
        if style == "cartoon" {
            inkOutlines = "original"; inkOutlineStrength = 1.0
            eyeShading = "clean"
            colorSaturation = 1.28; colorVibrance = 0.30
            colorContrast = 1.08; colorBrightness = 0.02
            characterTessellation = "medium"
            statusText = "Visual Style: Simpsons Cartoon (vivid cel-shading + clean eyes)"
        } else {
            inkOutlines = "original"; inkOutlineStrength = 1.0
            eyeShading = "original"
            colorSaturation = 1.0; colorVibrance = 0.0
            colorContrast = 1.0; colorBrightness = 0.0
            characterTessellation = "off"
            statusText = "Visual Style: Original (Xbox 360 default)"
        }
        isLoadingConfig = false
        saveConfig()
    }

    func resetDefaults() {
        isLoadingConfig = true
        frameRate = "30"; menuFrameRate = "30"; resolution = ""; fullscreen = true
        aspectRatio = "auto"; visualStyle = "cartoon"
        vsync = true; presentLetterbox = true
        resolutionScale = "1"; swapPostEffect = "fxaa"; presentEffect = "bilinear"
        casSharpness = 0.0; fsrSharpnessReduction = 0.2; anisotropicOverride = "-1"
        renderer = "native"; native2xMsaa = true; nativeGpuCalls = true; nativeResolveBufferMb = "256"
        characterTessellation = "off"; inkOutlines = "original"; inkOutlineStrength = 1.0
        eyeShading = "clean"; colorSaturation = 1.0; colorVibrance = 0.0
        colorContrast = 1.0; colorBrightness = 0.0
        audioMute = false; audioMaxQFrames = "8"; audioDialogueLevel = 1.0; subtitles = false
        playerMode = "1"; mnkMode = true; mnkSensitivity = 1.0; mnkInvertY = false; nativeButtonPrompts = true
        skipIntro = true; cutsceneSkip = true; cheatsEnabled = true; physicsStep = "steady"
        isLoadingConfig = false
        saveConfig()
        statusText = "Reset all settings to defaults"
    }

    func appendLog(_ msg: String) {
        logLines.append(msg)
        if logLines.count > 120 {
            logLines.removeFirst(logLines.count - 120)
        }
    }

    func browseForISO() {
        let panel = NSOpenPanel()
        panel.title = "Select Xbox 360 The Simpsons Game ISO"
        panel.canChooseFiles = true
        panel.canChooseDirectories = false
        panel.allowsMultipleSelection = false
        panel.allowedContentTypes = [UTType(filenameExtension: "iso") ?? .data]
        if panel.runModal() == .OK, let url = panel.url {
            installISO(from: url)
        }
    }

    func installISO(from isoURL: URL) {
        guard !isExtracting, !isRunningGame else { return }
        guard isoURL.pathExtension.lowercased() == "iso" else {
            statusText = "Please drop a valid .iso file"
            return
        }

        let extractBin = bundleMacOSDir.appendingPathComponent("extract-xiso")
        guard FileManager.default.isExecutableFile(atPath: extractBin.path) else {
            statusText = "Error: extract-xiso not found in app bundle"
            return
        }

        isExtracting = true
        logLines.removeAll()
        statusText = "Extracting \(isoURL.lastPathComponent)... (takes ~10–30 seconds)"
        appendLog("Starting ISO extraction: \(isoURL.path)")

        let targetDir = gameDataDir
        Task.detached { [weak self] in
            let fm = FileManager.default
            let stagingDir = targetDir.deletingLastPathComponent()
                .appendingPathComponent(".iso-install-\(UUID().uuidString)", isDirectory: true)
            defer { try? fm.removeItem(at: stagingDir) }

            let proc = Process()
            proc.executableURL = extractBin
            proc.arguments = ["-d", stagingDir.path, "-s", "-x", isoURL.path]

            let pipe = Pipe()
            proc.standardOutput = pipe
            proc.standardError = pipe

            let weakSelf = self
            let handle = pipe.fileHandleForReading
            handle.readabilityHandler = { fh in
                let data = fh.availableData
                guard !data.isEmpty, let chunk = String(data: data, encoding: .utf8) else { return }
                let lines = chunk.components(separatedBy: .newlines).filter { !$0.isEmpty }
                if let last = lines.last {
                    Task { @MainActor in
                        weakSelf?.appendLog(last)
                    }
                }
            }

            do {
                try fm.createDirectory(at: stagingDir, withIntermediateDirectories: true)
                try proc.run()
                proc.waitUntilExit()
                handle.readabilityHandler = nil
                let ok = proc.terminationStatus == 0 &&
                    fm.fileExists(atPath: stagingDir.appendingPathComponent("default.xex").path)
                if ok {
                    if fm.fileExists(atPath: targetDir.path) {
                        _ = try fm.replaceItemAt(targetDir, withItemAt: stagingDir)
                    } else {
                        try fm.moveItem(at: stagingDir, to: targetDir)
                    }
                }
                let code = proc.terminationStatus
                await MainActor.run {
                    guard let strongSelf = weakSelf else { return }
                    strongSelf.isExtracting = false
                    if ok {
                        strongSelf.refreshGameDataStatus()
                        strongSelf.statusText = "ISO installed! Launching The Simpsons Game..."
                        strongSelf.appendLog("Extraction complete! default.xex verified.")
                        strongSelf.launchGame()
                    } else {
                        strongSelf.refreshGameDataStatus()
                        strongSelf.statusText = "Extraction failed — make sure this is a valid Xbox 360 ISO."
                        strongSelf.appendLog("Error: extract-xiso exited with code \(code)")
                    }
                }
            } catch {
                handle.readabilityHandler = nil
                let errMsg = error.localizedDescription
                await MainActor.run {
                    weakSelf?.isExtracting = false
                    weakSelf?.statusText = "Failed to run extract-xiso: \(errMsg)"
                }
            }
        }
    }

    func launchGame() {
        guard !isRunningGame, !isExtracting else { return }
        guard let dataDir = activeGameDataDir() else {
            browseForISO()
            return
        }
        saveConfig()

        let simpsonsBin = bundleMacOSDir.appendingPathComponent("simpsons")
        guard FileManager.default.isExecutableFile(atPath: simpsonsBin.path) else {
            statusText = "Error: simpsons binary missing from app bundle"
            return
        }

        let proc = Process()
        proc.executableURL = simpsonsBin
        proc.currentDirectoryURL = appSupportDir
        proc.arguments = ["--game_data_root=\(dataDir.path)"]

        var env = ProcessInfo.processInfo.environment
        let icdCandidates = [
            bundleResourcesDir.appendingPathComponent("vulkan/icd.d/MoltenVK_icd.json").path,
            "/opt/homebrew/etc/vulkan/icd.d/MoltenVK_icd.json",
            "/usr/local/etc/vulkan/icd.d/MoltenVK_icd.json",
        ]
        if let icd = icdCandidates.first(where: { FileManager.default.fileExists(atPath: $0) }) {
            env["VK_DRIVER_FILES"] = icd
            env["VK_ICD_FILENAMES"] = icd
        }
        env["DYLD_LIBRARY_PATH"] = bundleFrameworksDir.path
        // MoltenVK Apple Silicon Metal optimizations (especially for 2K/4K render scale)
        env["MVK_CONFIG_USE_METAL_ARGUMENT_BUFFERS"] = "0"
        env["MVK_CONFIG_LOG_LEVEL"] = "1"
        env["MVK_CONFIG_DEBUG"] = "0"
        env["MVK_CONFIG_PERFORMANCE_TRACKING"] = "0"
        env["MVK_CONFIG_SYNCHRONOUS_QUEUE_SUBMITS"] = "0"
        env["MVK_CONFIG_FAST_MATH_ENABLED"] = "1"
        env["MVK_CONFIG_RESUME_LOST_DEVICE"] = "1"
        env["REX_CONFIG_PATH"] = configFile.path
        proc.environment = env

        proc.terminationHandler = { [weak self] p in
            Task { @MainActor [weak self] in
                guard let self else { return }
                self.isRunningGame = false
                self.gameProcess = nil
                self.loadConfig()
                self.statusText = p.terminationStatus == 0
                    ? "Game closed cleanly. Ready to play again."
                    : "Game exited (code \(p.terminationStatus))."
            }
        }

        do {
            try proc.run()
            gameProcess = proc
            isRunningGame = true
            statusText = "The Simpsons Game is running..."
        } catch {
            statusText = "Failed to launch game: \(error.localizedDescription)"
        }
    }

    func openAppSupportFolder() {
        NSWorkspace.shared.open(appSupportDir)
    }
}

// MARK: - SwiftUI Views

struct SettingRow<Control: View>: View {
    let title: String
    let subtitle: String?
    @ViewBuilder let control: () -> Control

    init(_ title: String, subtitle: String? = nil, @ViewBuilder control: @escaping () -> Control) {
        self.title = title
        self.subtitle = subtitle
        self.control = control
    }

    var body: some View {
        HStack(alignment: .center, spacing: 12) {
            VStack(alignment: .leading, spacing: 2) {
                Text(title)
                    .font(.system(size: 13, weight: .medium))
                if let subtitle {
                    Text(subtitle)
                        .font(.system(size: 11))
                        .foregroundStyle(.secondary)
                }
            }
            Spacer(minLength: 12)
            control()
        }
        .padding(.vertical, 2)
    }
}

struct LauncherView: View {
    @ObservedObject var model: LauncherModel
    @State private var selectedTab = 0

    var body: some View {
        VStack(spacing: 0) {
            // Top Header Bar
            HStack(spacing: 14) {
                if let icon = NSApp.applicationIconImage {
                    Image(nsImage: icon)
                        .resizable()
                        .frame(width: 48, height: 48)
                }
                VStack(alignment: .leading, spacing: 2) {
                    Text("The Simpsons Game")
                        .font(.system(size: 20, weight: .bold, design: .rounded))
                    Text("macOS Apple Silicon • Metal / MoltenVK")
                        .font(.system(size: 12))
                        .foregroundStyle(.secondary)
                }
                Spacer()
                HStack(spacing: 6) {
                    Circle()
                        .fill(model.gameDataInstalled ? Color.green : Color.orange)
                        .frame(width: 8, height: 8)
                    Text(model.gameDataInstalled ? "Game Ready" : "ISO Needed")
                        .font(.system(size: 12, weight: .semibold))
                }
                .padding(.horizontal, 11)
                .padding(.vertical, 5)
                .background(.quaternary, in: Capsule())
            }
            .padding(.horizontal, 20)
            .padding(.top, 16)
            .padding(.bottom, 12)

            // Segmented Tab Switcher (cleaner than cramped macOS TabView chrome)
            Picker("", selection: $selectedTab) {
                Text("Play & ISO").tag(0)
                Text("Advanced Settings").tag(1)
            }
            .labelsHidden()
            .pickerStyle(.segmented)
            .frame(width: 300)
            .padding(.bottom, 12)

            Divider()

            // Main Content Area (scrollable so nothing ever overflows or clips)
            Group {
                if selectedTab == 0 {
                    PlayTabView(model: model)
                } else {
                    AdvancedSettingsView(model: model)
                }
            }
            .frame(maxWidth: .infinity, maxHeight: .infinity)

            Divider()

            // Bottom Footer Bar
            HStack(spacing: 10) {
                Text(model.statusText)
                    .font(.system(size: 12))
                    .foregroundStyle(.secondary)
                    .lineLimit(1)
                    .truncationMode(.tail)
                Spacer(minLength: 8)
                if let credits = URL(string: "https://github.com/YesterMester/TheSimpsonsGameRecomp#credits") {
                    Link("Credits", destination: credits)
                }
                Button("Data Folder") {
                    model.openAppSupportFolder()
                }
                .buttonStyle(.bordered)
                .controlSize(.regular)

                Button(action: { model.launchGame() }) {
                    Label(model.isRunningGame ? "Running..." : "Play Game", systemImage: "play.fill")
                        .font(.system(size: 13, weight: .semibold))
                        .frame(minWidth: 116)
                }
                .buttonStyle(.borderedProminent)
                .controlSize(.large)
                .disabled(!model.gameDataInstalled || model.isExtracting || model.isRunningGame)
            }
            .padding(.horizontal, 20)
            .padding(.vertical, 12)
            .background(.bar)
        }
        .frame(minWidth: 660, idealWidth: 680, minHeight: 580, idealHeight: 620)
    }
}

struct PlayTabView: View {
    @ObservedObject var model: LauncherModel

    private let presetColumns = Array(repeating: GridItem(.flexible(), spacing: 8), count: 4)

    var body: some View {
        ScrollView {
            VStack(spacing: 14) {
                // Drag & Drop ISO Card
                ZStack {
                    RoundedRectangle(cornerRadius: 12, style: .continuous)
                        .fill(model.isDropTargeted ? Color.accentColor.opacity(0.14) : Color.secondary.opacity(0.07))
                        .overlay(
                            RoundedRectangle(cornerRadius: 12, style: .continuous)
                                .strokeBorder(
                                    model.isDropTargeted ? Color.accentColor : Color.secondary.opacity(0.3),
                                    style: StrokeStyle(lineWidth: 1.75, dash: [7, 5])
                                )
                        )

                    if model.isExtracting {
                        VStack(spacing: 8) {
                            ProgressView()
                                .controlSize(.regular)
                            Text("Extracting Xbox 360 ISO...")
                                .font(.system(size: 14, weight: .semibold))
                            if let last = model.logLines.last {
                                Text(last)
                                    .font(.system(size: 11, design: .monospaced))
                                    .foregroundStyle(.secondary)
                                    .lineLimit(1)
                                    .truncationMode(.middle)
                                    .padding(.horizontal, 16)
                            }
                        }
                        .padding(14)
                    } else {
                        HStack(spacing: 16) {
                            Image(systemName: model.gameDataInstalled ? "opticaldisc.fill" : "arrow.down.doc.fill")
                                .font(.system(size: 30))
                                .foregroundStyle(model.gameDataInstalled ? Color.green : Color.accentColor)
                            VStack(alignment: .leading, spacing: 3) {
                                Text(model.gameDataInstalled ? "Game Data Installed" : "Drop Xbox 360 ISO Here")
                                    .font(.system(size: 14, weight: .semibold))
                                Text(model.gameDataInstalled
                                     ? "Drop another .iso anytime to reinstall."
                                     : "Drag Simpsons Game, The (USA).iso here or browse.")
                                    .font(.system(size: 12))
                                    .foregroundStyle(.secondary)
                            }
                            Spacer()
                            Button("Browse ISO...") {
                                model.browseForISO()
                            }
                            .buttonStyle(.bordered)
                            .disabled(model.isExtracting || model.isRunningGame)
                        }
                        .padding(.horizontal, 20)
                        .padding(.vertical, 16)
                    }
                }
                .frame(minHeight: 84)
                .onDrop(of: [.fileURL], isTargeted: $model.isDropTargeted) { providers in
                    guard let provider = providers.first else { return false }
                    provider.loadItem(forTypeIdentifier: UTType.fileURL.identifier, options: nil) { item, _ in
                        guard let data = item as? Data,
                              let url = URL(dataRepresentation: data, relativeTo: nil) else { return }
                        Task { @MainActor in
                            model.installISO(from: url)
                        }
                    }
                    return true
                }

                // Performance Presets (equal-width 4-column grid)
                GroupBox {
                    LazyVGrid(columns: presetColumns, spacing: 8) {
                        Button(action: { model.applyPreset("30fps") }) {
                            VStack(spacing: 2) {
                                Text("30 FPS").font(.system(size: 12, weight: .semibold))
                                Text("Classic").font(.system(size: 10)).foregroundStyle(.secondary)
                            }
                            .frame(maxWidth: .infinity)
                            .padding(.vertical, 4)
                        }
                        .buttonStyle(.bordered)

                        Button(action: { model.applyPreset("balanced") }) {
                            VStack(spacing: 2) {
                                Text("60 FPS").font(.system(size: 12, weight: .semibold))
                                Text("Balanced").font(.system(size: 10)).foregroundStyle(.secondary)
                            }
                            .frame(maxWidth: .infinity)
                            .padding(.vertical, 4)
                        }
                        .buttonStyle(.bordered)

                        Button(action: { model.applyPreset("2k_perf") }) {
                            VStack(spacing: 2) {
                                Text("2K Fast").font(.system(size: 12, weight: .semibold))
                                Text("1440p • FSR").font(.system(size: 10)).foregroundStyle(.secondary)
                            }
                            .frame(maxWidth: .infinity)
                            .padding(.vertical, 4)
                        }
                        .buttonStyle(.bordered)

                        Button(action: { model.applyPreset("4k_perf") }) {
                            VStack(spacing: 2) {
                                Text("4K Fast").font(.system(size: 12, weight: .semibold))
                                Text("2160p • FSR").font(.system(size: 10)).foregroundStyle(.secondary)
                            }
                            .frame(maxWidth: .infinity)
                            .padding(.vertical, 4)
                        }
                        .buttonStyle(.bordered)
                    }
                    .padding(4)
                } label: {
                    Label("Performance Presets", systemImage: "gauge.with.dots.needle.67percent")
                        .font(.system(size: 12, weight: .semibold))
                }

                // Quick Settings
                GroupBox {
                    VStack(spacing: 10) {
                        SettingRow("Frame Rate") {
                            Picker("", selection: $model.frameRate) {
                                Text("30 FPS").tag("30")
                                Text("60 FPS").tag("60")
                                Text("120 FPS").tag("120")
                                Text("Max").tag("0")
                            }
                            .labelsHidden()
                            .pickerStyle(.segmented)
                            .frame(width: 310)
                            .onChange(of: model.frameRate) { model.saveConfig() }
                        }

                        Divider()

                        SettingRow("Render Scale") {
                            Picker("", selection: $model.resolutionScale) {
                                Text("1x 720p").tag("1")
                                Text("2x 2K").tag("2")
                                Text("3x 4K").tag("3")
                                Text("4x 5K").tag("4")
                            }
                            .labelsHidden()
                            .pickerStyle(.segmented)
                            .frame(width: 310)
                            .onChange(of: model.resolutionScale) { model.saveConfig() }
                        }

                        Divider()

                        SettingRow("Visual Style") {
                            Picker("", selection: $model.visualStyle) {
                                Text("Simpsons Cartoon").tag("cartoon")
                                Text("Original (Xbox 360)").tag("original")
                            }
                            .labelsHidden()
                            .pickerStyle(.segmented)
                            .frame(width: 310)
                            .onChange(of: model.visualStyle) { model.applyVisualStyle(model.visualStyle) }
                        }

                        Divider()

                        SettingRow("Aspect Ratio") {
                            Picker("", selection: $model.aspectRatio) {
                                Text("Auto").tag("auto")
                                Text("16:9").tag("16:9")
                                Text("16:10").tag("16:10")
                                Text("21:9").tag("21:9")
                                Text("4:3").tag("4:3")
                            }
                            .labelsHidden()
                            .pickerStyle(.segmented)
                            .frame(width: 310)
                            .onChange(of: model.aspectRatio) { model.saveConfig() }
                        }

                        Divider()

                        SettingRow("Players", subtitle: "1 Player blocks all Player 2 input") {
                            Picker("", selection: $model.playerMode) {
                                Text("1 Player").tag("1")
                                Text("2 Players (Co-op)").tag("2")
                            }
                            .labelsHidden()
                            .pickerStyle(.segmented)
                            .frame(width: 310)
                            .onChange(of: model.playerMode) { model.saveConfig() }
                        }

                        Divider()

                        HStack(spacing: 24) {
                            Toggle("Fullscreen", isOn: $model.fullscreen)
                                .onChange(of: model.fullscreen) { model.saveConfig() }
                            Toggle("Skip Intro Logos", isOn: $model.skipIntro)
                                .onChange(of: model.skipIntro) { model.saveConfig() }
                            Toggle("V-Sync", isOn: $model.vsync)
                                .onChange(of: model.vsync) { model.saveConfig() }
                            Spacer()
                        }
                        .padding(.top, 2)
                    }
                    .padding(8)
                } label: {
                    Label("Quick Settings", systemImage: "slider.horizontal.3")
                        .font(.system(size: 12, weight: .semibold))
                }
            }
            .padding(18)
        }
    }
}

struct AdvancedSettingsView: View {
    @ObservedObject var model: LauncherModel

    private let toggleColumns = [GridItem(.flexible(), alignment: .leading), GridItem(.flexible(), alignment: .leading)]

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 14) {
                // Display
                GroupBox {
                    VStack(spacing: 8) {
                        SettingRow("Gameplay Frame Rate") {
                            Picker("", selection: $model.frameRate) {
                                Text("30 FPS").tag("30")
                                Text("60 FPS").tag("60")
                                Text("90 FPS").tag("90")
                                Text("120 FPS").tag("120")
                                Text("144 FPS").tag("144")
                                Text("165 FPS").tag("165")
                                Text("240 FPS").tag("240")
                                Text("Unlimited").tag("0")
                            }
                            .labelsHidden()
                            .frame(width: 210)
                            .onChange(of: model.frameRate) { model.saveConfig() }
                        }
                        SettingRow("Menu Frame Rate") {
                            Picker("", selection: $model.menuFrameRate) {
                                Text("30 FPS (Recommended)").tag("30")
                                Text("60 FPS").tag("60")
                                Text("90 FPS").tag("90")
                                Text("120 FPS").tag("120")
                                Text("Match Gameplay").tag("0")
                            }
                            .labelsHidden()
                            .frame(width: 210)
                            .onChange(of: model.menuFrameRate) { model.saveConfig() }
                        }
                        SettingRow("Aspect Ratio", subtitle: "Auto keeps the shape the game drew") {
                            Picker("", selection: $model.aspectRatio) {
                                Text("Auto").tag("auto")
                                Text("Stretch to Screen").tag("fill")
                                Text("16:9 (Widescreen)").tag("16:9")
                                Text("16:10 (MacBook)").tag("16:10")
                                Text("21:9 (Ultrawide)").tag("21:9")
                                Text("4:3 (Classic)").tag("4:3")
                            }
                            .labelsHidden()
                            .frame(width: 210)
                            .onChange(of: model.aspectRatio) { model.saveConfig() }
                        }
                        SettingRow("Window Resolution") {
                            Picker("", selection: $model.resolution) {
                                Text("Default (720p)").tag("")
                                Text("1280×720 (720p)").tag("720p")
                                Text("1920×1080 (1080p)").tag("1080p")
                                Text("2560×1440 (2K / 1440p)").tag("1440p")
                                Text("3840×2160 (4K)").tag("4k")
                            }
                            .labelsHidden()
                            .frame(width: 210)
                            .onChange(of: model.resolution) { model.saveConfig() }
                        }
                        Divider()
                        LazyVGrid(columns: toggleColumns, spacing: 8) {
                            Toggle("Fullscreen", isOn: $model.fullscreen)
                                .onChange(of: model.fullscreen) { model.saveConfig() }
                            Toggle("V-Sync (FIFO)", isOn: $model.vsync)
                                .onChange(of: model.vsync) { model.saveConfig() }
                            Toggle("Keep Aspect Ratio Bars", isOn: $model.presentLetterbox)
                                .onChange(of: model.presentLetterbox) { model.saveConfig() }
                        }
                    }
                    .padding(8)
                } label: {
                    Label("Display", systemImage: "display")
                        .font(.system(size: 12, weight: .semibold))
                }

                // Graphics & 2K/4K Performance
                GroupBox {
                    VStack(spacing: 8) {
                        SettingRow("Renderer", subtitle: model.renderer == "experimental"
                                   ? "Shadows, particles and the HUD may differ. Anti-aliasing and colour settings don't apply"
                                   : nil) {
                            Picker("", selection: $model.renderer) {
                                Text("Native (Recommended)").tag("native")
                                Text("Legacy (Xbox EDRAM)").tag("fsi")
                                Text("Experimental (matas234)").tag("experimental")
                            }
                            .labelsHidden()
                            .frame(width: 210)
                            .onChange(of: model.renderer) { model.saveConfig() }
                        }
                        SettingRow("Internal Render Scale") {
                            Picker("", selection: $model.resolutionScale) {
                                Text("1x (1280×720)").tag("1")
                                Text("2x (2560×1440 / 2K)").tag("2")
                                Text("3x (3840×2160 / 4K)").tag("3")
                                Text("4x (5120×2880 / 5K)").tag("4")
                            }
                            .labelsHidden()
                            .frame(width: 210)
                            .onChange(of: model.resolutionScale) { model.saveConfig() }
                        }
                        SettingRow("Anti-Aliasing", subtitle: "Off gives higher FPS at 2K/4K") {
                            Picker("", selection: $model.swapPostEffect) {
                                Text("Off (Fastest)").tag("none")
                                Text("FXAA").tag("fxaa")
                                Text("FXAA Extreme").tag("fxaa_extreme")
                            }
                            .labelsHidden()
                            .frame(width: 210)
                            .onChange(of: model.swapPostEffect) { model.saveConfig() }
                        }
                        SettingRow("Image Scaling") {
                            Picker("", selection: $model.presentEffect) {
                                Text("Bilinear").tag("bilinear")
                                Text("CAS Sharpening").tag("cas")
                                Text("FSR 1 Upscaling").tag("fsr")
                            }
                            .labelsHidden()
                            .frame(width: 210)
                            .onChange(of: model.presentEffect) { model.saveConfig() }
                        }
                        SettingRow(String(format: "CAS Sharpness (%.2f)", model.casSharpness)) {
                            Slider(value: $model.casSharpness, in: 0...1, step: 0.05)
                                .frame(width: 210)
                                .onChange(of: model.casSharpness) { model.saveConfig() }
                        }
                        SettingRow(String(format: "FSR Softness (%.2f)", model.fsrSharpnessReduction)) {
                            Slider(value: $model.fsrSharpnessReduction, in: 0...2, step: 0.05)
                                .frame(width: 210)
                                .onChange(of: model.fsrSharpnessReduction) { model.saveConfig() }
                        }
                        SettingRow("Anisotropic Filtering") {
                            Picker("", selection: $model.anisotropicOverride) {
                                Text("Original").tag("-1")
                                Text("Off").tag("0")
                                Text("2x").tag("2")
                                Text("4x").tag("3")
                                Text("8x").tag("4")
                                Text("16x").tag("5")
                            }
                            .labelsHidden()
                            .frame(width: 210)
                            .onChange(of: model.anisotropicOverride) { model.saveConfig() }
                        }
                        SettingRow("GPU Resolve Buffer", subtitle: "Use 256–512 MB for 2K/4K") {
                            Picker("", selection: $model.nativeResolveBufferMb) {
                                Text("128 MB").tag("128")
                                Text("256 MB (Recommended)").tag("256")
                                Text("512 MB (4K)").tag("512")
                            }
                            .labelsHidden()
                            .frame(width: 210)
                            .onChange(of: model.nativeResolveBufferMb) { model.saveConfig() }
                        }
                        Divider()
                        LazyVGrid(columns: toggleColumns, spacing: 8) {
                            Toggle("Native 2x MSAA (Off = faster 2K/4K)", isOn: $model.native2xMsaa)
                                .onChange(of: model.native2xMsaa) { model.saveConfig() }
                            Toggle("Native GPU API Calls", isOn: $model.nativeGpuCalls)
                                .onChange(of: model.nativeGpuCalls) { model.saveConfig() }
                        }
                    }
                    .padding(8)
                } label: {
                    Label("Graphics & 2K/4K Performance", systemImage: "sparkles")
                        .font(.system(size: 12, weight: .semibold))
                }

                // Visual Style, Characters & Colour
                GroupBox {
                    VStack(spacing: 8) {
                        SettingRow("Visual Style Filter") {
                            Picker("", selection: $model.visualStyle) {
                                Text("Simpsons Cartoon").tag("cartoon")
                                Text("Original (Xbox 360)").tag("original")
                            }
                            .labelsHidden()
                            .frame(width: 210)
                            .onChange(of: model.visualStyle) { model.applyVisualStyle(model.visualStyle) }
                        }
                        SettingRow("Character Tessellation") {
                            Picker("", selection: $model.characterTessellation) {
                                Text("Off").tag("off")
                                Text("Low").tag("low")
                                Text("Medium").tag("medium")
                                Text("High").tag("high")
                            }
                            .labelsHidden()
                            .frame(width: 210)
                            .onChange(of: model.characterTessellation) { model.saveConfig() }
                        }
                        SettingRow("Ink Outlines") {
                            Picker("", selection: $model.inkOutlines) {
                                Text("Original").tag("original")
                                Text("Soft").tag("soft")
                                Text("Off").tag("off")
                            }
                            .labelsHidden()
                            .frame(width: 210)
                            .onChange(of: model.inkOutlines) { model.saveConfig() }
                        }
                        SettingRow(String(format: "Outline Strength (%.2f)", model.inkOutlineStrength)) {
                            Slider(value: $model.inkOutlineStrength, in: 0...1, step: 0.05)
                                .frame(width: 210)
                                .onChange(of: model.inkOutlineStrength) { model.saveConfig() }
                        }
                        SettingRow("Eye Shading") {
                            Picker("", selection: $model.eyeShading) {
                                Text("Clean (Cartoon)").tag("clean")
                                Text("Original").tag("original")
                            }
                            .labelsHidden()
                            .frame(width: 210)
                            .onChange(of: model.eyeShading) { model.saveConfig() }
                        }
                        SettingRow(String(format: "Saturation (%.2f)", model.colorSaturation)) {
                            Slider(value: $model.colorSaturation, in: 0...2, step: 0.05)
                                .frame(width: 210)
                                .onChange(of: model.colorSaturation) { model.saveConfig() }
                        }
                        SettingRow(String(format: "Vibrance (%.2f)", model.colorVibrance)) {
                            Slider(value: $model.colorVibrance, in: -1...1, step: 0.05)
                                .frame(width: 210)
                                .onChange(of: model.colorVibrance) { model.saveConfig() }
                        }
                        SettingRow(String(format: "Contrast (%.2f)", model.colorContrast)) {
                            Slider(value: $model.colorContrast, in: 0.5...1.5, step: 0.05)
                                .frame(width: 210)
                                .onChange(of: model.colorContrast) { model.saveConfig() }
                        }
                        SettingRow(String(format: "Brightness (%.2f)", model.colorBrightness)) {
                            Slider(value: $model.colorBrightness, in: -0.25...0.25, step: 0.025)
                                .frame(width: 210)
                                .onChange(of: model.colorBrightness) { model.saveConfig() }
                        }
                    }
                    .padding(8)
                } label: {
                    Label("Visual Style, Characters & Colour", systemImage: "paintbrush")
                        .font(.system(size: 12, weight: .semibold))
                }

                // Audio
                GroupBox {
                    VStack(spacing: 8) {
                        SettingRow("Audio Buffer Size") {
                            Picker("", selection: $model.audioMaxQFrames) {
                                Text("8 (Ultra-Low Latency)").tag("8")
                                Text("16 (Low Latency)").tag("16")
                                Text("32 (Normal)").tag("32")
                                Text("64 (Large)").tag("64")
                            }
                            .labelsHidden()
                            .frame(width: 210)
                            .onChange(of: model.audioMaxQFrames) { model.saveConfig() }
                        }
                        SettingRow(String(format: "Dialogue Level (%.2f)", model.audioDialogueLevel)) {
                            Slider(value: $model.audioDialogueLevel, in: 0...2, step: 0.05)
                                .frame(width: 210)
                                .onChange(of: model.audioDialogueLevel) { model.saveConfig() }
                        }
                        Divider()
                        LazyVGrid(columns: toggleColumns, spacing: 8) {
                            Toggle("Mute Audio", isOn: $model.audioMute)
                                .onChange(of: model.audioMute) { model.saveConfig() }
                            Toggle("Always Show Subtitles", isOn: $model.subtitles)
                                .onChange(of: model.subtitles) { model.saveConfig() }
                        }
                    }
                    .padding(8)
                } label: {
                    Label("Audio", systemImage: "speaker.wave.2")
                        .font(.system(size: 12, weight: .semibold))
                }

                // Input & Gameplay
                GroupBox {
                    VStack(spacing: 8) {
                        SettingRow("Player Mode", subtitle: "1 Player disables Player 2 input completely") {
                            Picker("", selection: $model.playerMode) {
                                Text("1 Player (No P2 Input)").tag("1")
                                Text("2 Players (Co-op)").tag("2")
                            }
                            .labelsHidden()
                            .frame(width: 210)
                            .onChange(of: model.playerMode) { model.saveConfig() }
                        }
                        SettingRow(String(format: "Mouse Sensitivity (%.2f)", model.mnkSensitivity)) {
                            Slider(value: $model.mnkSensitivity, in: 0.05...5.0, step: 0.05)
                                .frame(width: 210)
                                .onChange(of: model.mnkSensitivity) { model.saveConfig() }
                        }
                        SettingRow("Physics Step") {
                            Picker("", selection: $model.physicsStep) {
                                Text("Steady (Recommended)").tag("steady")
                                Text("Original").tag("original")
                            }
                            .labelsHidden()
                            .frame(width: 210)
                            .onChange(of: model.physicsStep) { model.saveConfig() }
                        }
                        Divider()
                        LazyVGrid(columns: toggleColumns, spacing: 8) {
                            Toggle("Keyboard & Mouse", isOn: $model.mnkMode)
                                .onChange(of: model.mnkMode) { model.saveConfig() }
                            Toggle("Invert Mouse Y", isOn: $model.mnkInvertY)
                                .onChange(of: model.mnkInvertY) { model.saveConfig() }
                            Toggle("Native Button Prompts", isOn: $model.nativeButtonPrompts)
                                .onChange(of: model.nativeButtonPrompts) { model.saveConfig() }
                            Toggle("Skip Intro Logos", isOn: $model.skipIntro)
                                .onChange(of: model.skipIntro) { model.saveConfig() }
                            Toggle("Skip Cutscenes", isOn: $model.cutsceneSkip)
                                .onChange(of: model.cutsceneSkip) { model.saveConfig() }
                            Toggle("Enable Cheats (Cmd+D / F2)", isOn: $model.cheatsEnabled)
                                .onChange(of: model.cheatsEnabled) { model.saveConfig() }
                        }
                    }
                    .padding(8)
                } label: {
                    Label("Input & Gameplay", systemImage: "gamecontroller")
                        .font(.system(size: 12, weight: .semibold))
                }

                HStack {
                    Spacer()
                    Button("Reset All Settings to Defaults") {
                        model.resetDefaults()
                    }
                    .buttonStyle(.bordered)
                }
            }
            .padding(18)
        }
    }
}

// MARK: - AppDelegate & Entrypoint

@MainActor
final class AppDelegate: NSObject, NSApplicationDelegate {
    var model: LauncherModel!
    var window: NSWindow?

    func applicationDidFinishLaunching(_ notification: Notification) {
        model = LauncherModel()
        let view = LauncherView(model: model)
        let win = NSWindow(
            contentRect: NSRect(x: 0, y: 0, width: 680, height: 620),
            styleMask: [.titled, .closable, .miniaturizable, .resizable],
            backing: .buffered,
            defer: false
        )
        win.title = "The Simpsons Game — macOS Launcher"
        win.minSize = NSSize(width: 660, height: 580)
        win.center()
        win.contentView = NSHostingView(rootView: view)
        win.makeKeyAndOrderFront(nil)
        self.window = win
        NSApp.activate(ignoringOtherApps: true)
    }

    func application(_ application: NSApplication, open urls: [URL]) {
        if let iso = urls.first(where: { $0.pathExtension.lowercased() == "iso" }) {
            Task { @MainActor in
                model.installISO(from: iso)
            }
        }
    }

    func applicationShouldTerminateAfterLastWindowClosed(_ sender: NSApplication) -> Bool {
        true
    }
}

MainActor.assumeIsolated {
    let app = NSApplication.shared
    app.setActivationPolicy(.regular)
    let delegate = AppDelegate()
    app.delegate = delegate
    app.run()
}
