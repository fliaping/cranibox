import Foundation
import IOKit.pwr_mgt

/// Wakes sleeping displays on incoming remote connections and prevents idle display sleep while a viewer is connected.
@HostActor
enum PlatformPower {
    private static var displaySleepAssertion: IOPMAssertionID = 0
    private static var hasDisplayAssertion = false

    /// Declares local user activity to wake a dark or sleeping display immediately.
    static func wakeDisplay() {
        var id: IOPMAssertionID = 0
        let result = IOPMAssertionDeclareUserActivity(
            "TailRemote remote desktop session" as CFString,
            kIOPMUserActiveLocal,
            &id
        )
        if result == kIOReturnSuccess {
            IOPMAssertionRelease(id)
        }
    }

    /// Holds a display-sleep prevention assertion while at least one remote viewer is active.
    static func setSessionActive(_ active: Bool) {
        if active {
            wakeDisplay()
            guard !hasDisplayAssertion else { return }
            var id: IOPMAssertionID = 0
            let result = IOPMAssertionCreateWithName(
                kIOPMAssertionTypePreventUserIdleDisplaySleep as CFString,
                IOPMAssertionLevel(kIOPMAssertionLevelOn),
                "Active TailRemote remote desktop session" as CFString,
                &id
            )
            if result == kIOReturnSuccess {
                displaySleepAssertion = id
                hasDisplayAssertion = true
            }
        } else if hasDisplayAssertion {
            IOPMAssertionRelease(displaySleepAssertion)
            displaySleepAssertion = 0
            hasDisplayAssertion = false
        }
    }
}
