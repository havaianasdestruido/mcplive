import re, pathlib
h = pathlib.Path(__file__).parents[2] / "src/artcraft/artcraftcatalog.h"
s = h.read_text()
apps = re.findall(r'\{"([\w-]+)","([\w ]+)","([\w-]+-cli)"', s)
assert len(apps) == 20, apps
assert len({a[0] for a in apps}) == 20, "duplicate ids"
assert len({a[2] for a in apps}) == 20, "duplicate clis"
assert all(c == i + "-cli" for i, n, c in apps), apps
for must in ("photocraft", "vectorcraft", "filmcraft", "soundcraft", "anicraft", "effectcraft"):
    assert any(a[0] == must for a in apps), must
# formats are bare lowercase extensions (no leading dot, no spaces)
fmts = re.findall(r'\{"([\w-]+)","[\w ]+","[\w-]+-cli",\{([^}]*)\}', s)
for app_id, fmt_list in fmts:
    for f in re.findall(r'"([^"]*)"', fmt_list):
        assert f == f.lower() and not f.startswith(".") and " " not in f, (app_id, f)
print("catalog ok", len(apps))
