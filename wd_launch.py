#!/usr/bin/env python3
"""Open an Android app inside Waydroid's single full-UI window.

`waydroid app launch` switches Waydroid to per-app windows (waydroid.active_apps=<pkg>), which
leaves stale, black windows behind and resizes the game every time Hyprland tiles a new one.
This keeps active_apps="Waydroid" (one window, Android manages the apps inside it) and only asks
Android to start the app, fullscreen without system bars.

Usage: wd_launch.py <package>
"""
import sys

sys.path.insert(0, "/usr/lib/waydroid")
import tools  # noqa: E402
from tools.actions import app_manager  # noqa: E402
from tools.interfaces import IPlatform  # noqa: E402


def launch_in_full_ui(args):
    def now():
        platform = IPlatform.get_service(args)
        if not platform:
            raise SystemExit("Waydroid platform service not available")
        platform.setprop("waydroid.active_apps", "Waydroid")
        platform.launchApp(args.PACKAGE)
        platform.settingsPutString(2, "policy_control", "immersive.full=*")
    app_manager.maybeLaunchLater(args, now)


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    app_manager.launch = launch_in_full_ui
    sys.argv = ["waydroid", "app", "launch", sys.argv[1]]
    sys.exit(tools.main())
