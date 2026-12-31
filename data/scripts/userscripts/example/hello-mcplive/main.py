# SPDX-FileCopyrightText: 2026 mcplive contributors
# SPDX-License-Identifier: GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL
"""Example user script (Phase 18).

The host calls run(api, params): `api` exposes exactly the surface the
manifest's permissions declare (here only project.read), and `params`
holds the manifest parameters after UI/MCP values are merged over the
defaults. Raising an exception is safe: the host shows the traceback
and rolls back any edit the script made.
"""


def run(api, params):
    clips = api.project.clips()
    message = f"{params['greeting']}: the timeline has {len(clips)} clip(s)."
    if params["shout"]:
        message = message.upper()
    api.log(message)
    return message
