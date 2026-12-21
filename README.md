# xreal-filemanager

[![GitHub Sponsors](https://img.shields.io/badge/GitHub%20Sponsors-%D0%BE%D1%82%20%245-EA4AAA?labelColor=24292f&logo=githubsponsors&logoColor=white)](https://github.com/sponsors/davnozdu) [![PayPal](https://img.shields.io/badge/PayPal-%D0%BF%D0%BE%D0%B4%D0%B4%D0%B5%D1%80%D0%B6%D0%B0%D1%82%D1%8C%20%D0%BF%D1%80%D0%BE%D0%B5%D0%BA%D1%82-00457C?labelColor=0070ba&logo=paypal&logoColor=white)](https://paypal.me/davnozdu) [![ЮMoney](https://davnozdu.github.io/support/badges/yoomoney.svg)](https://yoomoney.ru/to/41001241988579)

Простой нативный файловый менеджер для очков **XREAL One Pro** с ручным
монтированием томов NFS, проверкой совместимости видеофайла перед запуском
и автоматическим открытием в штатном плеере `xreal_miniplay`.

## Возможности

- **Умная проверка перед воспроизведением:** при выборе файла выполняется
  быстрая проверка заголовка через библиотеки FFmpeg очков (`libavformat.so.60` /
  `libavcodec.so.60` из `/usrdata/opt/ffmpeg60/lib`, `probesize=512 КБ`) в
  изолированном дочернем процессе с таймаутом. Если видео поддерживается
  (`H.264`, `HEVC 8-bit`, `VP9`, `VP8`, `MPEG-4` и др. до `1920×1080`), файл
  сразу открывается в `xreal_miniplay`. Если нет — выводится сообщение
  **«Формат не поддерживается»** с причиной (нет видеопотока, нет декодера,
  `> 1080p`, `AV1`, `10-bit HEVC`, изображение и т.д.).
- **Ручное монтирование NFS и SMB2/SMB3 (без автомонтирования):** при запуске
  том не монтируется автоматически. Подключение запускается вручную через
  **Настройки → Смонтировать том**.
  - **NFS / NFSv4 (`PROTO=nfs`):** через встроенный драйвер ядра очков (`mount -t nfs`).
  - **SMB2 / SMB3 (`PROTO=smb`):** через встроенный `libsmb2` + ядерный `/dev/fuse`
    с **1 МБ буфером предзагрузки (read-ahead)** и кэшированием каталогов
    (`QueryDirectory` за 1 сетевой запрос) — для быстрого открытия папок и
    плавного воспроизведения 1080p видео без тормозов.
- **Отдельный файл подключения:** `/usrdata/opt/var/nfs.conf` хранит протокол
  (`PROTO=nfs` или `PROTO=smb`), сервер, экспорт/шару, точку монтирования и
  параметры авторизации (`USER`, `PASSWORD`, `DOMAIN`, `AUTH`).
- **Сохранение позиции воспроизведения (последние 80 файлов):** по умолчанию
  включено (`REMEMBER_POS=1`). При повторном открытии файл продолжается с
  последнего места (`--start-ms`), а текущая позиция считывается из
  `--status-fd` плеера и хранится в `/usrdata/opt/var/filemanager_positions.tsv`
  (LRU на 80 последних файлов; при досмотре ≥95% позиция очищается). Можно
  отключить в **Настройках**.
- **Сортировка по умолчанию:** по дате (сначала новые), настраивается и
  сохраняется в `/usrdata/opt/var/filemanager.conf`.

## Управление кнопками очков

| Кнопка | Действие |
|---|---|
| `+` / `−` (качельки громкости) | Перемещение вверх / вниз по списку и меню |
| Центральная кнопка (`X`) | Открыть папку / проверить и воспроизвести видео / выбрать пункт |
| `ALT` (короткое нажатие) | Назад (родительская папка / закрыть меню или настройки) |
| `ALT` (зажатие ≥ 0.55 с) | **Контекстное меню**: Копировать, Вырезать, Вставить сюда, Настройки, Выход, Закрыть |

## Файл подключения NFS (`/usrdata/opt/var/nfs.conf`)

Пример лежит в `device/nfs.conf.example`:

```ini
PROTO=nfs
SERVER=192.168.0.205
EXPORT=/Multimedia
MOUNTPOINT=/mnt/nfs
VERSION=3
AUTH=sys
USER=
PASSWORD=
OPTIONS=nolock,soft,timeo=30,retrans=2,tcp
```

## Сборка и проверка

```bash
python3 build.py          # сборка aarch64 для очков -> dist/xreal_filemanager
python3 build.py --test   # юнит-тесты (NFS конфиг, сортировка, copy/move, probe)
```

## Установка на очки

Скопируйте `dist/xreal_filemanager` и файлы из `device/` на очки (например, через
`tar | ssh` + `sync`) и выполните `sh install.sh`. После этого пункт **Files**
появится в меню лаунчера.

## Поддержать проект

Проект делается в свободное время и бесплатно. Если он сэкономил вам время — можно отблагодарить:

[![GitHub Sponsors](https://img.shields.io/badge/GitHub%20Sponsors-%D0%BE%D1%82%20%245-EA4AAA?labelColor=24292f&logo=githubsponsors&logoColor=white)](https://github.com/sponsors/davnozdu) [![PayPal](https://img.shields.io/badge/PayPal-%D0%BF%D0%BE%D0%B4%D0%B4%D0%B5%D1%80%D0%B6%D0%B0%D1%82%D1%8C%20%D0%BF%D1%80%D0%BE%D0%B5%D0%BA%D1%82-00457C?labelColor=0070ba&logo=paypal&logoColor=white)](https://paypal.me/davnozdu) [![ЮMoney](https://davnozdu.github.io/support/badges/yoomoney.svg)](https://yoomoney.ru/to/41001241988579)

Спонсорство по желанию: код и релизы остаются открытыми для всех.
