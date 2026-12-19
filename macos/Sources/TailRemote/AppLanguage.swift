import Foundation

enum LanguagePreference: String, CaseIterable, Sendable {
    case system = "system"
    case en = "en"
    case zhHans = "zh-Hans"
    case zhHant = "zh-Hant"
    case ja = "ja"
    case ko = "ko"
    case de = "de"
    case fr = "fr"
    case es = "es"
    case pt = "pt"

    var nativeName: String? {
        switch self {
        case .system: return nil
        case .en: return "English"
        case .zhHans: return "简体中文"
        case .zhHant: return "繁體中文"
        case .ja: return "日本語"
        case .ko: return "한국어"
        case .de: return "Deutsch"
        case .fr: return "Français"
        case .es: return "Español"
        case .pt: return "Português"
        }
    }

    static func resolveSystem(_ preferredLanguages: [String] = Locale.preferredLanguages) -> String {
        for raw in preferredLanguages {
            if let matched = matchSupported(raw) {
                return matched
            }
        }
        return "en"
    }

    static func matchSupported(_ raw: String) -> String? {
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        guard !trimmed.isEmpty else { return nil }
        let lower = trimmed.lowercased()
        if lower.hasPrefix("zh") {
            if lower.contains("hant") || lower.contains("-tw") || lower.contains("_tw")
                || lower.contains("-hk") || lower.contains("_hk")
                || lower.contains("-mo") || lower.contains("_mo") {
                return "zh-Hant"
            }
            return "zh-Hans"
        }
        let base = lower.replacingOccurrences(of: "_", with: "-").split(separator: "-").first.map(String.init) ?? lower
        switch base {
        case "en", "ja", "ko", "de", "fr", "es", "pt":
            return base
        default:
            return nil
        }
    }
}

@MainActor
final class AppLanguage {
    static let shared = AppLanguage()
    static let didChangeNotification = Notification.Name("TailRemoteAppLanguageDidChange")

    var preference: LanguagePreference {
        didSet {
            guard preference != oldValue else { return }
            SettingsStore.saveLanguage(preference.rawValue)
            onLanguageChanged?(resolvedCode)
            NotificationCenter.default.post(name: Self.didChangeNotification, object: nil)
        }
    }

    var onLanguageChanged: ((String) -> Void)?

    private init() {
        let saved = SettingsStore.loadLanguage()
        self.preference = LanguagePreference(rawValue: saved) ?? .system
    }

    var resolvedCode: String {
        if preference == .system {
            return LanguagePreference.resolveSystem()
        }
        return preference.rawValue
    }

    func label(for pref: LanguagePreference) -> String {
        if let native = pref.nativeName { return native }
        return t("lang.system")
    }

    func t(_ key: String, _ args: [String: String] = [:]) -> String {
        let code = resolvedCode
        let raw = Self.strings[code]?[key] ?? Self.strings["en"]?[key] ?? key
        guard !args.isEmpty else { return raw }
        var out = raw
        for (k, v) in args {
            out = out.replacingOccurrences(of: "{\(k)}", with: v)
        }
        return out
    }

    static func t(_ key: String, _ args: [String: String] = [:]) -> String {
        shared.t(key, args)
    }
}
