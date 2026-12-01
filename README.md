# jcl-esp-ui

On-device UI engine: status pages, settings menus, button and touch input.

Display-independent views (title, status corner, rows, toast). Your app provides status pages; menus are generated from jcl-settings and edits go through its transactions. Input: one button (short = next, long = select, 10 s hold = factory reset with an on-screen countdown) and/or touch (tap, swipe). Screen timeout, identify flash, toasts for changes made elsewhere, status LED colours. Displays plug in through a small interface (see jcl-esp-displays).

Part of the jcl libraries (category: ESP firmware). Used by [ble-tracking](https://github.com/jeremy-lx-design/ble-tracking).

## API

- `jcl_ui.h`
- `jcl_view.h`

## Dependencies

- [jcl-settings](https://github.com/jeremy-lx-design/jcl-settings), [jcl-esp-base](https://github.com/jeremy-lx-design/jcl-esp-base)

jcl libraries don't include their dependencies as submodules: the project
using them adds every jcl library it needs, once, side by side.

## Use

```
git submodule add https://github.com/jeremy-lx-design/jcl-esp-ui libs/jcl-esp-ui
```

ESP-IDF: add the folder to `EXTRA_COMPONENT_DIRS` in your project's CMakeLists.txt and
`REQUIRES jcl-esp-ui` in your component.

## License

MIT, see LICENSE.
