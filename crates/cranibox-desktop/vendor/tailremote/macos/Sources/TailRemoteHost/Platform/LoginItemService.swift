import Foundation
import ServiceManagement

@HostActor
enum LoginItemService {
    private static var pending: Task<Void, Error>?

    static func configureIfNeeded(onComplete: @escaping @HostActor () -> Void) {
        guard !UserDefaults.standard.bool(forKey: "ConfiguredLoginItem") else { return }
        let previous = pending
        pending = Task<Void, Error>.detached(priority: .utility) {
            _ = await previous?.result
            let service = SMAppService.mainApp
            var registered = false
            do {
                if service.status != .enabled && service.status != .requiresApproval {
                    try service.register()
                }
                registered = true
            } catch {
                NSLog("TailRemote login item: %@", error.localizedDescription)
            }
            let didRegister = registered
            PlatformStatusCache.shared.invalidate()
            await HostActor.run {
                if didRegister { UserDefaults.standard.set(true, forKey: "ConfiguredLoginItem") }
                onComplete()
            }
        }
    }

    static func setEnabled(_ enabled: Bool) async throws {
        try await enqueue(enabled: enabled).value
    }

    private static func enqueue(enabled: Bool) -> Task<Void, Error> {
        let previous = pending
        let operation = Task.detached(priority: .utility) {
            _ = await previous?.result
            let service = SMAppService.mainApp
            defer { PlatformStatusCache.shared.invalidate() }
            if enabled {
                if service.status != .enabled && service.status != .requiresApproval {
                    try service.register()
                }
            } else {
                try await service.unregister()
            }
        }
        pending = operation
        return operation
    }
}
