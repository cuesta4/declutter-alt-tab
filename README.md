# Declutter Alt+Tab

A [Windhawk](https://windhawk.net) mod for Windows 11 that hides windows belonging to a Snap Group from Alt+Tab, so only the group itself is listed. When the group is broken, its windows show up again. The taskbar and Task View (Win+Tab) are untouched.

## Install

1. In Windhawk, click **Create a new mod**.
2. Replace the editor contents with [`declutter-alt-tab.wh.cpp`](declutter-alt-tab.wh.cpp).
3. Compile (Ctrl+B) and enable the mod.

## How it works

- Alt+Tab builds its window list through `CVirtualDesktop::IsViewVisible`. While `XamlAltTabViewHost` is being created, the mod reports windows in a Snap Group as not visible. It asks Windows directly through `TaskGroupDataModel::TryFindGroupWithWindow`.
- Windows decides whether a group is visible by checking its member windows with that same function, so the filter is suspended inside `DesktopTaskGroupsSwitchItemController::IsGroupVisibleOnDesktop`. That keeps the group entry itself in the list.

The `TaskGroups` interfaces are internal and undocumented. Their IIDs and vtable slots come from `twinui.pcshell.dll` on build 26200 and may change in future Windows releases.

## License

GPL-3.0
