# Third-Party Notices

**OBS LKVM** (`obs-lkvm.dll`) is licensed under the [MIT License](LICENSE).
When built or run inside OBS Studio, it interfaces with or embeds the following open-source third-party components:

---

## 1. nlohmann/json (Header-Only, Embedded at Compile Time)

- **Project**: https://github.com/nlohmann/json
- **Version**: 3.12.0
- **License**: MIT License
- **Copyright**: Copyright (c) 2013-2025 Niels Lohmann

Permission is hereby granted, free of charge, to any person obtaining a copy of this software and associated documentation files (the "Software"), to deal in the Software without restriction, including without limitation the rights to use, copy, modify, merge, publish, distribute, sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is furnished to do so, subject to the following conditions: The above copyright notice and this permission notice shall be included in all copies or substantial portions of the Software.

---

## 2. OBS Studio SDK (Dynamic Runtime Dependency)

- **Project**: https://github.com/obsproject/obs-studio
- **Target API**: OBS Studio 33.0.x (`obs.dll`, `obs-frontend-api.dll` — provided by the user's OBS Studio installation; **not** redistributed by OBS LKVM)
- **License**: GNU General Public License v2.0 or later (GPL-2.0-or-later)

OBS LKVM dynamically links against `obs.dll` and `obs-frontend-api.dll` supplied by OBS Studio at runtime and does not redistribute any OBS Studio binaries.

---

## 3. Qt 6 (Dynamic Runtime Dependency via OBS Studio)

- **Project**: https://www.qt.io/ (OBS prebuilt SDK via https://github.com/obsproject/obs-deps)
- **Target Version**: Qt 6.x (`Qt6Core.dll`, `Qt6Gui.dll`, `Qt6Widgets.dll` — provided by the user's OBS Studio installation; **not** redistributed by OBS LKVM)
- **License**: GNU Lesser General Public License v3.0 (LGPL-3.0-only) / GPL-3.0-only

OBS LKVM dynamically links against the Qt 6 runtime libraries bundled with OBS Studio and does not redistribute any Qt binaries.
