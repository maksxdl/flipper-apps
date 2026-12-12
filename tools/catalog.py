"""Збирає catalog.json з application.fam кожної програми: назва, категорія, версія, опис."""
import glob
import json
import os
import sys

apps = []


class _AppType:
    def __getattr__(self, name):
        return name


def App(**kw):
    apps.append(kw)


out_dir = sys.argv[1] if len(sys.argv) > 1 else "out"
catalog = []
for fam in sorted(glob.glob("apps/*/application.fam")):
    apps.clear()
    # Деякі fam (напр. ProtoPirate) читають defines.h через app_manifest_path
    # і виконують власну логіку, тож даємо цю змінну й не валимо збірку,
    # якщо конкретний fam не вдалося прочитати.
    try:
        with open(fam, encoding="utf-8") as f:
            exec(f.read(), {
                "App": App,
                "FlipperAppType": _AppType(),
                "app_manifest_path": os.path.abspath(fam),
            })
    except Exception as e:
        print(f"пропускаю {fam}: {e}", file=sys.stderr)
        continue
    for a in apps:
        file = a["appid"] + ".fap"
        if not os.path.exists(os.path.join(out_dir, file)):
            continue
        catalog.append({
            "file": file,
            "appid": a["appid"],
            "name": a.get("name", a["appid"]),
            "category": a.get("fap_category", "Tools"),
            "version": str(a.get("fap_version", "")).strip("()").replace(", ", "."),
            "description": a.get("fap_description", ""),
        })

with open(os.path.join(out_dir, "catalog.json"), "w", encoding="utf-8") as f:
    json.dump({"apps": catalog}, f, ensure_ascii=False, indent=2)
print(json.dumps(catalog, ensure_ascii=False, indent=2))
