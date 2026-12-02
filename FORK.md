# alvr-pico

Форк [ALVR](https://github.com/alvr-org/ALVR) для PICO 4 Ultra з PICO Motion Trackers.
Ліцензія та авторські права ALVR збережені (див. `LICENSE`, MIT).

## Відмінності від ALVR
- Виправлено переплутані таз і груди для PICO Motion Trackers (з липня 2025 точка хребта
  йшла на трекер таза, а таз — на трекер грудей).
- Збірка на GitHub Actions при кожному push: Windows-стрімер і APK для шолома
  (вкладка Actions → останній запуск → Artifacts).

## Налаштування для PICO
У панелі ALVR на ПК:
- *Headset → Emulation mode*: **Pico 4**; *Controllers → Emulation mode*: **Pico 4**.
- *Headset → Body tracking*: увімкнути, джерело **BD → Body Tracking**, вихід **Fake Vive Trackers**.
- Перед першим запуском відкалібруйте трекери в застосунку «Motion Tracker» на шоломі.
