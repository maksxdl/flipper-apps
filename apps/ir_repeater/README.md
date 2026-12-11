# IR Repeater для Flipper Zero

Застосунок бере сигнал із збереженого .ir файлу і відправляє його багато разів окремими натисканнями.

## Як користуватись

1. Apps → Infrared → IR Repeater.
2. Обрати файл .ir (власний пульт з папки infrared або універсальний з infrared/assets).
3. Обрати сигнал (кнопку).
4. Налаштувати:
   - Mode: Count (кількість натискань) або Time (скільки секунд працювати)
   - Presses: кількість натискань для режиму Count
   - Seconds: тривалість для режиму Time
   - Pause: пауза між натисканнями
5. Натиснути OK на ">> START <<". Back зупиняє відправку.

## Збирання через ufbt

```
pip install --upgrade ufbt
cd ir_repeater
ufbt update          # SDK під офіційну прошивку
ufbt                 # збірка, .fap з'явиться в dist/
ufbt launch          # залити на Flipper через USB і запустити
```

Для Unleashed або Momentum потрібно вказати їхній SDK, наприклад:
`ufbt update --index-url=https://up.unleashedflip.com/directory.json`

Можна просто скопіювати dist/ir_repeater.fap на SD-карту в apps/Infrared/.
