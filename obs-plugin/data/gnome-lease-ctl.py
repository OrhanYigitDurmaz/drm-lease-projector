#!/usr/bin/env python3
"""
Dynamic GNOME Mutter DisplayConfig detach-for-lease & restore helper for obs-drm-lease.
Talks directly to org.gnome.Mutter.DisplayConfig (same D-Bus API as /usr/bin/gdctl)
to snapshot the exact multi-monitor layout (modes, HDR color-mode, scale, positions),
offer an external connector for Wayland DRM leasing, and restore the exact layout on stop.
"""

import json
import os
import sys
from pathlib import Path
from gi.repository import Gio, GLib

DBUS_NAME = "org.gnome.Mutter.DisplayConfig"
DBUS_PATH = "/org/gnome/Mutter/DisplayConfig"
DBUS_IFACE = "org.gnome.Mutter.DisplayConfig"
METHOD_TEMPORARY = 1


def state_file_path() -> Path:
    runtime_dir = os.environ.get("XDG_RUNTIME_DIR") or f"/run/user/{os.getuid()}"
    return Path(runtime_dir) / "obs-drm-lease-saved-display.json"


def normalize_conn(name: str) -> str:
    if name.upper().startswith("HDMI-A-"):
        return "HDMI-" + name[7:]
    return name


def get_proxy() -> Gio.DBusProxy:
    return Gio.DBusProxy.new_for_bus_sync(
        Gio.BusType.SESSION,
        Gio.DBusProxyFlags.NONE,
        None,
        DBUS_NAME,
        DBUS_PATH,
        DBUS_IFACE,
        None,
    )


def parse_state(proxy: Gio.DBusProxy):
    variant = proxy.call_sync(
        "GetCurrentState", None, Gio.DBusCallFlags.NO_AUTO_START, -1, None
    )
    unpacked = variant.unpack()
    serial, raw_monitors, raw_logical, raw_props = unpacked

    monitors = {}
    for spec, raw_modes, mprops in raw_monitors:
        connector, vendor, product, mserial = spec
        modes = []
        current_mode = None
        preferred_mode = None
        for mode_id, w, h, rate, pref_scale, supp_scales, mode_props in raw_modes:
            m = {
                "id": mode_id,
                "width": w,
                "height": h,
                "rate": rate,
                "preferred_scale": pref_scale,
                "supported_scales": supp_scales,
                "is_current": bool(mode_props.get("is-current", False)),
                "is_preferred": bool(mode_props.get("is-preferred", False)),
            }
            modes.append(m)
            if m["is_current"]:
                current_mode = m
            if m["is_preferred"] and preferred_mode is None:
                preferred_mode = m
        if preferred_mode is None and modes:
            preferred_mode = modes[0]

        monitors[connector] = {
            "connector": connector,
            "vendor": vendor,
            "product": product,
            "serial": mserial,
            "modes": modes,
            "current_mode": current_mode,
            "preferred_mode": preferred_mode,
            "is_builtin": bool(mprops.get("is-builtin", False)),
            "is_for_lease": bool(mprops.get("is-for-lease", False)),
            "color_mode": mprops.get("color-mode"),
            "rgb_range": mprops.get("rgb-range"),
        }

    logical_monitors = []
    for x, y, scale, transform, is_primary, lmspecs, _lprops in raw_logical:
        conns = [c for (c, _v, _p, _s) in lmspecs if c in monitors]
        if not conns:
            continue
        logical_monitors.append(
            {
                "x": x,
                "y": y,
                "scale": float(scale),
                "transform": int(transform),
                "is_primary": bool(is_primary),
                "connectors": conns,
            }
        )

    return {
        "serial": serial,
        "monitors": monitors,
        "logical_monitors": logical_monitors,
        "layout_mode": raw_props.get("layout-mode", 1),
        "supports_changing_layout_mode": bool(
            raw_props.get("supports-changing-layout-mode", False)
        ),
    }


def normalize_positions_and_primary(lms: list[dict]):
    if not lms:
        return
    min_x = min(lm["x"] for lm in lms)
    min_y = min(lm["y"] for lm in lms)
    for lm in lms:
        lm["x"] -= min_x
        lm["y"] -= min_y
    if not any(lm["is_primary"] for lm in lms):
        lms[0]["is_primary"] = True


def apply_config(
    proxy: Gio.DBusProxy,
    state: dict,
    logical_entries: list[dict],
    lease_connectors: list[str],
):
    lm_tuples = []
    for lm in logical_entries:
        mon_tuples = []
        for mentry in lm["monitors"]:
            opts = {}
            if mentry.get("color_mode") is not None:
                opts["color-mode"] = GLib.Variant("u", int(mentry["color_mode"]))
            if mentry.get("rgb_range") is not None:
                opts["rgb-range"] = GLib.Variant("u", int(mentry["rgb_range"]))
            mon_tuples.append((mentry["connector"], mentry["mode_id"], opts))
        lm_tuples.append(
            (
                int(lm["x"]),
                int(lm["y"]),
                float(lm["scale"]),
                int(lm["transform"]),
                bool(lm["is_primary"]),
                mon_tuples,
            )
        )

    props = {}
    if state["supports_changing_layout_mode"] and state["layout_mode"] is not None:
        props["layout-mode"] = GLib.Variant("u", int(state["layout_mode"]))

    if lease_connectors:
        lease_tuples = []
        for c in lease_connectors:
            m = state["monitors"][c]
            lease_tuples.append((m["connector"], m["vendor"], m["product"], m["serial"]))
        props["monitors-for-lease"] = GLib.Variant("a(ssss)", lease_tuples)

    params = GLib.Variant(
        "(uua(iiduba(ssa{sv}))a{sv})",
        (int(state["serial"]), METHOD_TEMPORARY, lm_tuples, props),
    )
    proxy.call_sync(
        "ApplyMonitorsConfig", params, Gio.DBusCallFlags.NO_AUTO_START, -1, None
    )


def pick_target_connector(state: dict, requested: str) -> str:
    monitors = state["monitors"]
    if requested and requested.lower() != "auto":
        req_norm = normalize_conn(requested)
        for c in monitors:
            if normalize_conn(c).lower() == req_norm.lower():
                return c
        raise RuntimeError(f"Connector '{requested}' is not connected")

    # Prefer an already-for-lease external monitor if present
    for c, m in monitors.items():
        if m["is_for_lease"] and not m["is_builtin"]:
            return c

    # Prefer external HDMI-*, then other non-builtin outputs
    externals = [c for c, m in monitors.items() if not m["is_builtin"]]
    if not externals:
        raise RuntimeError("No external monitor/projector connected")
    hdmi = [c for c in externals if c.upper().startswith("HDMI")]
    return hdmi[0] if hdmi else externals[0]


def format_kms_mode(m: dict) -> str:
    return f"{m['width']}x{m['height']}@{m['rate']:.3f}"


def cmd_detach(requested: str):
    proxy = get_proxy()
    state = parse_state(proxy)
    target = pick_target_connector(state, requested)
    tmon = state["monitors"][target]

    chosen_mode = tmon["current_mode"] or tmon["preferred_mode"]
    mode_str = format_kms_mode(chosen_mode) if chosen_mode else ""

    # If already marked for-lease in Mutter, don't overwrite the saved desktop layout
    if tmon["is_for_lease"]:
        print(f"CONNECTOR={target}")
        print(f"MODE={mode_str}")
        return

    # Snapshot current desktop layout before detaching target
    saved_lms = []
    remaining_lms = []
    for lm in state["logical_monitors"]:
        saved_mons = []
        rem_mons = []
        for c in lm["connectors"]:
            m = state["monitors"][c]
            cmode = m["current_mode"] or m["preferred_mode"]
            mentry = {
                "connector": c,
                "mode_id": cmode["id"],
                "width": cmode["width"],
                "height": cmode["height"],
                "rate": cmode["rate"],
                "color_mode": m["color_mode"],
                "rgb_range": m["rgb_range"],
            }
            saved_mons.append(mentry)
            if c != target:
                rem_mons.append(mentry)

        saved_lms.append(
            {
                "x": lm["x"],
                "y": lm["y"],
                "scale": lm["scale"],
                "transform": lm["transform"],
                "is_primary": lm["is_primary"],
                "monitors": saved_mons,
            }
        )
        if rem_mons:
            remaining_lms.append(
                {
                    "x": lm["x"],
                    "y": lm["y"],
                    "scale": lm["scale"],
                    "transform": lm["transform"],
                    "is_primary": lm["is_primary"],
                    "monitors": rem_mons,
                }
            )

    if not remaining_lms:
        raise RuntimeError(f"Refusing to detach '{target}' because no desktop monitor would remain")

    existing_leases = [
        c for c, m in state["monitors"].items() if m["is_for_lease"] and c != target
    ]

    snapshot = {
        "layout_mode": state["layout_mode"],
        "detached_connector": target,
        "logical_monitors": saved_lms,
        "monitors_for_lease": existing_leases,
    }
    state_file_path().write_text(json.dumps(snapshot, indent=2))

    normalize_positions_and_primary(remaining_lms)
    apply_config(proxy, state, remaining_lms, existing_leases + [target])

    print(f"CONNECTOR={target}")
    print(f"MODE={mode_str}")


def cmd_restore():
    proxy = get_proxy()
    state = parse_state(proxy)
    sf = state_file_path()

    if sf.exists():
        snapshot = json.loads(sf.read_text())
        restored_lms = []
        for lm in snapshot.get("logical_monitors", []):
            valid_mons = []
            for mentry in lm.get("monitors", []):
                c = mentry["connector"]
                if c not in state["monitors"]:
                    continue
                live_m = state["monitors"][c]
                available_ids = {m["id"] for m in live_m["modes"]}
                mode_id = mentry["mode_id"]
                if mode_id not in available_ids:
                    fallback = live_m["current_mode"] or live_m["preferred_mode"]
                    mode_id = fallback["id"]
                valid_mons.append(
                    {
                        "connector": c,
                        "mode_id": mode_id,
                        "color_mode": mentry.get("color_mode"),
                        "rgb_range": mentry.get("rgb_range"),
                    }
                )
            if valid_mons:
                restored_lms.append(
                    {
                        "x": lm["x"],
                        "y": lm["y"],
                        "scale": lm["scale"],
                        "transform": lm["transform"],
                        "is_primary": lm["is_primary"],
                        "monitors": valid_mons,
                    }
                )

        if restored_lms:
            normalize_positions_and_primary(restored_lms)
            leases = [
                c
                for c in snapshot.get("monitors_for_lease", [])
                if c in state["monitors"]
            ]
            apply_config(proxy, state, restored_lms, leases)
        sf.unlink(missing_ok=True)
        return

    # Fallback if state file missing: re-attach any currently for-lease monitor on the right
    leased = [c for c, m in state["monitors"].items() if m["is_for_lease"]]
    if not leased:
        return

    lms = []
    max_right = 0
    for lm in state["logical_monitors"]:
        mons = []
        w_phys = 1920
        for c in lm["connectors"]:
            m = state["monitors"][c]
            cm = m["current_mode"] or m["preferred_mode"]
            w_phys = cm["width"]
            mons.append(
                {
                    "connector": c,
                    "mode_id": cm["id"],
                    "color_mode": m["color_mode"],
                    "rgb_range": m["rgb_range"],
                }
            )
        lms.append(
            {
                "x": lm["x"],
                "y": lm["y"],
                "scale": lm["scale"],
                "transform": lm["transform"],
                "is_primary": lm["is_primary"],
                "monitors": mons,
            }
        )
        right = lm["x"] + round(w_phys / lm["scale"])
        if right > max_right:
            max_right = right

    for c in leased:
        m = state["monitors"][c]
        pm = m["preferred_mode"]
        lms.append(
            {
                "x": max_right,
                "y": 0,
                "scale": 1.0,
                "transform": 0,
                "is_primary": False,
                "monitors": [
                    {
                        "connector": c,
                        "mode_id": pm["id"],
                        "color_mode": m["color_mode"],
                        "rgb_range": m["rgb_range"],
                    }
                ],
            }
        )
        max_right += pm["width"]

    normalize_positions_and_primary(lms)
    apply_config(proxy, state, lms, [])


def main():
    if len(sys.argv) < 2 or sys.argv[1] not in ("detach", "restore"):
        print(f"Usage: {sys.argv[0]} detach [CONNECTOR|auto] | restore", file=sys.stderr)
        sys.exit(1)

    try:
        if sys.argv[1] == "detach":
            req = sys.argv[2] if len(sys.argv) > 2 else "auto"
            cmd_detach(req)
        else:
            cmd_restore()
    except Exception as exc:
        print(f"[gnome-lease-ctl] ERROR: {exc}", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
