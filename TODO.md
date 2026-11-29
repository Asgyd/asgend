# ASGEND — открытые задачи

Пакеты работ 1.0.0 (контракты, Control Plane, Execution Node, Qt, Flutter/Android, память проекта, артефакты, интеграция) завершены; итоговое состояние — в [docs/RELEASE_STATUS.md](docs/RELEASE_STATUS.md) и [CHANGELOG.md](CHANGELOG.md). Дальнейший план по направлениям — [docs/ROADMAP.md](docs/ROADMAP.md).

## После 1.0.0

- [ ] Несколько реплик Control Plane: общий rate limiter и long-poll notifier (сейчас поддерживается одна реплика на БД).
- [ ] Оценка retrieval и query planner на размеченном людьми корпусе; снять пометку EXPERIMENTAL с `asgend-memory query --plan` / `--rerank`.
- [ ] Ручная проверка удалённого сценария (pairing, secure storage, экспорт) на физическом Android-устройстве; сканирование QR камерой.
- [ ] Qt: импорт/экспорт настроек, system tray и уведомления, полная локализация; пакеты AppImage/Flatpak/PKGBUILD.
- [ ] Кросс-архитектурная сборка (aarch64) и матрица поддерживаемых целей.
- [ ] Декомпозиция локального UI в `clients/asgend_flutter/lib/main.dart`.
- [ ] Веб-панель: серверные push-уведомления (SSE/long-poll) вместо периодического опроса событий задач.
