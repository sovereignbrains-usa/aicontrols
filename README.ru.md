[English](README.md) · Русский

# AIControls

[![release 0.1.145](https://img.shields.io/badge/release-0.1.145-4c92ff)](https://github.com/sovereignbrains-usa/aicontrols/releases)
[![MIT](https://img.shields.io/github/license/sovereignbrains-usa/aicontrols)](LICENSE)
[![build](https://github.com/sovereignbrains-usa/aicontrols/actions/workflows/build.yml/badge.svg)](https://github.com/sovereignbrains-usa/aicontrols/actions/workflows/build.yml)

Нативный клиент чата под Windows: [Claude Code](https://docs.claude.com/en/docs/claude-code) и Grok Build в одном окне.
Инструменты с подтверждением, секреты, терминал, браузер и репозитории GitHub.
C++23, Win32, Direct2D и DirectWrite. Без Electron, один exe.

> Не официальный продукт Anthropic или xAI. «Claude» — товарный знак Anthropic.
> Клиент запускает установленные у вас `claude.exe` и `grok.exe` и разговаривает с ними.

Текущая сборка — **0.1.145**.

## Что умеет

**Чат**
- Оба агента в одном списке. Смена модели продолжает тот же разговор: вторая сторона получает переписку.
- Ответы потоком, markdown: заголовки, списки, цитаты, ссылки, таблицы, код.
- Вложения: файлы и снимки (`+`, `Ctrl+U`, `Ctrl+V`, перетаскивание); картинки ужимаются до 1568 px. Голос — `Ctrl+M`.
- Ролик (mp4, webm, mov) уходит несколькими кадрами. Звука в них нет.
- Сообщение можно отправить, пока идёт ответ. `Esc` — остановить.
- Выделение текста мышью, `Ctrl+C`. Модель и effort, в том числе Auto; Ultracode (много агентов в фоне) — там же, под effort. Кольцо лимитов; время сброса — по Москве.
- Права отдельно у Claude и у Grok: Спрашивать, Файлы без вопросов, Auto, План, Без вопросов.
- Название чата придумывает Grok по первому вопросу и ответу (2–6 слов, до 48 знаков); переименование важнее.
- Когда ответ готов или инструмент ждёт разрешения, а окно не перед глазами — уведомление Windows и мигание кнопки на панели. Клик открывает этот чат.
- В меню аккаунта — уведомления, прямой выход и по строке на Claude и Grok. Строка показывает версию; нажатие проверяет её, а если вышла новая — обновляет. Выход — на строке каждого подключения.

**Инструменты** — свой MCP-сервер внутри клиента: `run_command` (PowerShell),
`read_file`, `write_file`, `edit_file`, `list_directory`, `screenshot`, `browser`, `list_chats`, `read_chat`,
`drive_search`, `drive_read`, `remind`. У команды и файловых есть `on`: `user@host[:port]` — то же действие на сервере через ssh
(ключ, затем пароль из секрета `ssh user@host`). Чтение локально без вопроса, кроме режима «Спрашивать»;
запись, команда, снимок, браузер и любой `on` ждут «Разрешить», если режим этого требует. «Без вопросов» не спрашивает.
На карточке записанного файла внизу — «Открыть» и «В папке», статус «Готово» остаётся в заголовке.

**Grok** своими инструментами ищет в сети и делает картинки и видео (Imagine). Его `read_file` и `grep` не спрашивают
и пишутся строкой в ленту. Помощник один: `aicontrols:hand` — те же инструменты, без своего шелла.

**Секреты** — «имя → значение» в файле, зашифрованном DPAPI (привязан к учётной записи Windows).
Модель видит только имена: значения подставляются в команду (`env_secrets` или `{{secret:ИМЯ}}`)
и вырезаются из вывода. В сайдбаре они по группам: серверы, ключи SSH, подписки, GitHub, Google Drive, Cloudflare, Groq, дом, другое. У утёкшего имени стоит метка.

**Окно**
- Слева вкладки «Чаты | Проекты»: поиск, возраст чата, точка модели, черновик, удаление в корзину с «Вернуть».
- Проект — папка, в которой работают его чаты: «Общее», любая папка или репозиторий GitHub.
  Клон — в `%USERPROFILE%\projects`, токен из секрета `GITHUB`. Память Claude у всех проектов одна.
- Терминал и браузер — левая колонка, кнопки в шапке рядом с панелью. Терминал: PowerShell, ConPTY, вкладки.
  Браузер: WebView2, свой профиль, не профиль пользователя, поиск — Startpage. Локальные адреса он не открывает.
  Под адресом — закладки облачных ИИ (ChatGPT, Claude, Gemini, Grok, Qwen, DeepSeek…), Cloudflare, GitHub и Google Диска; звёздочка в поле добавляет страницу,
  правая кнопка — порядок и удаление, средняя — в новой вкладке. Входы в аккаунты хранит профиль браузера.
  В нём же открываются входы в Claude, Grok, GitHub и Google Drive и ссылки из чата; в системный браузер — правой кнопкой
  по ссылке или вкладке.
- Жучок внизу панели — журнал сбоев: красные строки чатов, ошибки браузера и названий, падения клиента из отчётов Windows.
  Красная точка — есть неразобранные; «Разобрать новые» кладёт только их в сообщение и помечает разобранными.
- Полосы прокрутки тянутся мышью, средняя кнопка прокручивает, как в браузере. Своя шапка вместо заголовка окна.
- Обновляется само. Скачанный установщик сверяйте с `.sha256` рядом с ним.
  После установки открывается тот же чат.
- Инструмент `ask`: вопрос другой модели через её бесплатный API (Gemini, Groq, OpenRouter, Mistral, Cerebras, DeepSeek, Qwen) —
  длинный текст сжать, черновик, перевод; в чат возвращается только ответ. Ключ — секрет `GEMINI_API_KEY`, `GROQ_API_KEY`,
  `OPENROUTER_API_KEY`, `MISTRAL_API_KEY`, `CEREBRAS_API_KEY`, `DEEPSEEK_API_KEY` или `DASHSCOPE_API_KEY`. Каждый вызов спрашивает.
- Трафик CLI идёт через мост на 127.0.0.1: напрямую, иначе sing-box `127.0.0.1:2080`, иначе `ssh -D`.
  Локальные адреса мост не пускает.

## Что нужно

- Windows 10 1809+ или Windows 11 (x64).
- [Claude Code](https://docs.claude.com/en/docs/claude-code/setup) — `claude.exe` в `%USERPROFILE%\.local\bin` или в `PATH` — и/или
  Grok Build — `grok.exe` в `%USERPROFILE%\.grok\bin` или в `PATH`.
- Для репозиториев GitHub — Git для Windows (если его нет в `PATH`, клиент найдёт его там, куда он установлен) и токен в секрете `GITHUB`.
- Для вкладки браузера — среда WebView2 (на Windows 11 она уже есть).

Готовые установщики — на странице [releases](https://github.com/sovereignbrains-usa/aicontrols/releases). Сборка из исходников — в [docs/build.md](docs/build.md).

## Где что лежит

Настройки — `%APPDATA%\AIControls\settings.json`, секреты — `%APPDATA%\AIControls\secrets.bin`, их заголовки и подписи в списке (только у тебя) —
`%APPDATA%\AIControls\secret-labels.json`, например `{ "ssh root@203.0.113.10": { "heading": "Серверы", "title": "Мой VPS", "hint": "Амстердам", "rank": 0 } }` (поля необязательны; `leaked` — значение мелькнуло в чате),
связка частей одного чата — `%APPDATA%\AIControls\chats.json`.
Журнал сбоев — `%LOCALAPPDATA%\AIControls\journal.jsonl`,
закладки — `%LOCALAPPDATA%\AIControls\bookmarks.json` и значки сайтов в `favicons\`.
Сами чаты лежат у CLI: Claude — `%USERPROFILE%\.claude\projects`, Grok — `%USERPROFILE%\.grok\sessions`.

## Лицензия

Код — [MIT](LICENSE). Шрифты в `assets/fonts` (Unbounded, Geist, JetBrains Mono) — SIL Open Font License, см. [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md).

Уязвимость — в [SECURITY.md](SECURITY.md).
