# jcl-esp-ui

On-device UI engine: status pages, settings menus, button and touch input.

Display-independent views (title, status corner, rows, toast). Your app provides status pages; menus are generated from jcl-settings and edits go through its transactions. "Other nodes" opens the same menus for another device of the system (jcl-esp-connect peers): its values are fetched while its screens are open and changes are sent as signed RPC. Input: one button (short = next, long = select, 10 s hold = factory reset with an on-screen countdown) and/or touch (tap, swipe). Screens never turn off on their own (nodes in enclosures have no reachable button): idle, they dim; a blackout setting turns screens and LED off, and a press or touch shows the screens for 30 s. Rows can carry an icon that graphic displays show instead of the label. Identify flash, toasts for changes made elsewhere, status LED colours. Displays plug in through a small interface (see jcl-esp-displays).

Part of the jcl libraries (category: ESP firmware). Used by [ble-tracking](https://github.com/jeremy-lx-design/ble-tracking).

## API

- `jcl_ui.h`
- `jcl_view.h`

## Dependencies

- [jcl-settings](https://github.com/jeremy-lx-design/jcl-settings), [jcl-esp-base](https://github.com/jeremy-lx-design/jcl-esp-base), [jcl-esp-connect](https://github.com/jeremy-lx-design/jcl-esp-connect), [jcl-json](https://github.com/jeremy-lx-design/jcl-json)

jcl libraries don't include their dependencies as submodules: the project
using them adds every jcl library it needs, once, side by side.

## Use

```
git submodule add https://github.com/jeremy-lx-design/jcl-esp-ui libs/jcl-esp-ui
```

ESP-IDF: add the folder to `EXTRA_COMPONENT_DIRS` in your project's CMakeLists.txt and
`REQUIRES jcl-esp-ui` in your component.

Build-time sizes (`JCL_UI_STACK`) have defaults in the headers. To change them, put
a `jcl_config.h` on your include path; every jcl header reads it first. ESP-IDF:
`idf_build_set_property(INCLUDE_DIRECTORIES <dir> APPEND)` before `project()`.

## License

MIT, see LICENSE.
