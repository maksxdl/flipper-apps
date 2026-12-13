#!/usr/bin/env bash
# Chief Cooker написаний на C++: деякі секції виходять із довгими
# мангл-іменами (_Z...), і за словами автора через це на пристрої не
# вистачає пам'яті на екрані Scan. Тут той самий фікс, що в його
# scripts/build-and-clear.py — коротко перейменовуємо такі секції
# після звичайної збірки ufbt, замість лишньої pip-залежності (lief).
set -u
FAP="$1"
BIN="$HOME/.ufbt/toolchain/current/bin"
OBJCOPY="$BIN/arm-none-eabi-objcopy"
READELF="$BIN/arm-none-eabi-readelf"

if [ -z "$FAP" ] || [ ! -f "$FAP" ]; then
    echo "postbuild.sh: не знайдено $FAP, пропускаю" >&2
    exit 0
fi
if [ ! -x "$OBJCOPY" ] || [ ! -x "$READELF" ]; then
    echo "postbuild.sh: не знайдено arm-none-eabi-objcopy/readelf, пропускаю" >&2
    exit 0
fi

i=0
"$READELF" -S "$FAP" 2>/dev/null | awk '{print $2}' | grep '_Z' | while read -r name; do
    i=$((i + 1))
    echo "postbuild.sh: перейменовую $name -> _s$i"
    "$OBJCOPY" "$FAP" --rename-section "${name}=_s${i}" || true
done

exit 0
