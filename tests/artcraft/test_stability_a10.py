"""Regression tests (stability a10): hostile JSON / OTIO limits / template slots.
Runnable standalone (python3 test_stability_a10.py) or under pytest."""
import copy, json, pathlib, sys
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parents[2] / "tools/artcraft"))
import formats, otio_bridge as bridge, templates

ROOT = pathlib.Path(__file__).resolve().parents[2]


def rejects(fn):
    try:
        fn()
    except ValueError:
        return
    raise AssertionError("expected ValueError")


def test_formats():
    assert [a["id"] for a in formats.app_for("x.PSD ")] == ["photocraft"]
    assert formats.app_for(".psd") == []  # A05: hidden name, no stem/extension
    assert formats.app_for("README") == [] and formats.app_for("x.psd.bak") == []
    rejects(lambda: formats.app_for("x.psd\x00.png"))


def test_otio_limits():
    m = bridge.manifest("seq1", ["b.mp4", "a.wav"])  # A05: duplicates rejected
    assert m["media"] == ["a.wav", "b.mp4"] and bridge.validate(m)
    m["lossy"].append("MUTATED")
    assert "MUTATED" not in bridge.manifest("s", ["a.wav"])["lossy"]
    for bad in ("clip.mp4", ["/etc/passwd"], ["../secret.mp4"],
                [r"C:\clip.mp4"], ["a\x00.mp4"], ["x"] * 10001):
        rejects(lambda bad=bad: bridge.manifest("s", bad))
    rejects(lambda: bridge.manifest("s", ["a.wav"], direction="sideways"))
    rejects(lambda: bridge.manifest("s", []))  # A05: empty media rejected
    rejects(lambda: bridge.validate({"kind": "x", "schema": 99, "media": "no"}))
    rejects(lambda: bridge.validate(None))


def test_template_slots():
    starter = json.loads((ROOT / "data/artcraft/templates/mcplive-template.json").read_text())
    assert templates.validate(copy.deepcopy(starter))
    for mutate in (
        lambda t: t["profile"].update(width=True),
        lambda t: t["profile"].update(height=-1),
        lambda t: t["profile"].update(fps=[25, 0]),
        lambda t: t.update(tracks="V1"),
        lambda t: t["placeholders"].append(dict(t["placeholders"][0])),
        lambda t: t["placeholders"][0].update(slot="../../etc/passwd"),
        lambda t: t["placeholders"][0].update(app="evilcraft"),
        lambda t: t["placeholders"][0].update(app="vectorcraft", format="psd"),
    ):
        t = copy.deepcopy(starter); mutate(t)
        rejects(lambda t=t: templates.validate(t))


if __name__ == "__main__":
    test_formats(); test_otio_limits(); test_template_slots(); print("ok")
