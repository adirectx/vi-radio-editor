# VI Radio Editor

[**Скачать для Windows x64**](https://github.com/adirectx/vi-radio-editor/releases/latest) · [English](#english) · [Исходники плагина](plugin) · [Сообщить об ошибке](https://github.com/adirectx/vi-radio-editor/issues)

Соберите свои станции из MP3 и слушайте их в штатном радио GTA VI. Одну и ту же станцию можно услышать и в машине, и из приёмника в игровом мире. Расстояние, направление и препятствия учитывает сама игра.

![Радио в машине с пользовательскими станциями и регулировкой громкости](screenshots/vehicle-radio-ru.png)

## Два способа замены

| | На лету | Замена игровых файлов |
|---|---|---|
| Где хранится музыка | В ваших папках с MP3 | В игровых архивах |
| Сколько треков | От 1 до 4096 на станцию | Зависит от слотов и длительности треков |
| Общий банк | Не используется | Изменение может затронуть несколько станций |
| Что требуется | Игровой плагин и совместимый лаунчер | Оригинальные архивы, свободное место и FFmpeg |

В режиме «На лету» можно обновить одну станцию или несколько. Остальной эфир сохранится. Не удаляйте и не перемещайте MP3 после применения. В JSON проект хранит пути к исходным файлам.

![Русская версия редактора с плейлистом LOVE RADIO](screenshots/editor-ru.png)

## Первый запуск

1. Скачайте **VI-Radio-Editor-1.0.0-win64.zip** из раздела [Releases](https://github.com/adirectx/vi-radio-editor/releases/latest). Распакуйте в отдельную папку. Закройте игру и лаунчер.
2. Для VODKA и Vodka Continued скопируйте папки **mods** и **plugins** из каталога **Launcher** в папку с EXE лаунчера. Если мод уже стоял, сначала сохраните копию старых файлов и папки **mods/vi-radio/radio-live**. Папки нужно объединить, остальные моды оставьте на месте.
3. Проверьте наличие **mods/ViceHook.dll**. Если файла нет, в настройках редактора нажмите **Установить ViceHook 0.36.0**. Для штатной строки громкости в машине нужен [VISE](https://github.com/letilav0/VISE/releases). Проверялась версия 1.2.0. Лаунчер и VISE устанавливаются отдельно. Не включайте VolumeTiers одновременно с VI Radio Vehicle.
4. Запустите **VI Radio Editor.exe**, выберите **Подхват на лету** и откройте папку игры с **audio.rpf**. Выберите исходную станцию слева, добавьте папку MP3 справа и свяжите станции кнопкой с цепочкой. Выберите замену эфира.
5. Нажмите **Применить эфир**, отметьте нужные станции и выберите папку лаунчера. При первой установке запустите игру после применения профиля. Для смены рамки откройте **Рамка радио → Выбрать лаунчер**. Если редактор попросит, укажите **data.rpf**. Смена рамки требует перезапуска игры.

В меню радио машины громкость переключается треугольником, **Y** или **F7**. Доступны три уровня. Для отката профиля закройте игру, сохраните текущую папку **radio-live** и верните нужную папку **.radio-live-….previous** под именем **radio-live**.

## Совместимость и ограничения

- Windows x64, WebView2 и библиотеки Visual C++ x64. Целевая сборка игры **1.0.2.1**, раскладка архивов **930.048.020**. Проверялись VODKA и Vodka Continued. Поддержка других лаунчеров зависит от их загрузчика плагинов.
- В профиль «На лету» записываются треки, подписи и название станции. Логотипы со скриншотов относятся к авторской установке. Редактор не переносит логотипы через профиль MP3.
- Для записи архивов положите **ffmpeg.exe** с поддержкой libopus рядом с EXE редактора. [Где получить FFmpeg](https://ffmpeg.org/download.html). Перед записью сохраните отдельную копию оригинальных архивов. Полная замена доступна для подходящих трековых станций. Редактор проверяет вместимость и показывает отчёт перед записью.
- Музыка, личные плейлисты, игра и лаунчеры в комплект не входят. Скриншоты показывают пример настройки. Версию 1.0.0 можно проверить по файлу **SHA256SUMS.txt** на странице релиза.

## English

[**Download for Windows x64**](https://github.com/adirectx/vi-radio-editor/releases/latest) · [Plugin source](plugin) · [Report an issue](https://github.com/adirectx/vi-radio-editor/issues)

VI Radio Editor maps your local MP3 playlists to existing GTA VI radio stations. The game places the broadcast in the world, so the same station can play in a vehicle and on a nearby radio with in-game spatial audio.

**Live mode** reads 1 to 4096 MP3s per station directly from disk. Shared banks and original slot lengths do not apply. Update selected stations while keeping the rest of the profile intact. Keep the files in place. The project JSON stores file paths.

**Archive mode** writes supported track-based stations to game archives. Slot capacity, duration and shared banks matter here. Back up the originals, close the game and place a Windows build of [FFmpeg](https://ffmpeg.org/download.html) with libopus support next to the editor as **ffmpeg.exe**. Review the report before committing the write.

### Live mode setup

1. Extract **VI-Radio-Editor-1.0.0-win64.zip** from [Releases](https://github.com/adirectx/vi-radio-editor/releases/latest). Close the game and launcher. Back up any existing mod files, including **mods/vi-radio/radio-live**.
2. For VODKA or Vodka Continued, merge **Launcher/mods** and **Launcher/plugins** into the launcher directory. Keep other mods in place. If **mods/ViceHook.dll** is missing, use **Install ViceHook 0.36.0** in the editor. The native vehicle volume row needs [VISE](https://github.com/letilav0/VISE/releases), tested with 1.2.0. Disable standalone VolumeTiers when using VI Radio Vehicle.
3. Run **VI Radio Editor.exe**, choose live mode and open the game folder containing **audio.rpf**. Choose an original station, add a playlist on the right, choose replacement mode and link both stations with the chain button.
4. Apply the selected stations and choose the launcher folder. Start the game. Change vehicle radio volume with **Triangle**, **Y** or **F7** while the radio menu is open. Frame changes take effect after restart. Select the local **data.rpf** if prompted.
5. To roll back a live update, close the game, back up **radio-live** and rename the desired **.radio-live-….previous** directory to **radio-live**.

Windows x64, WebView2 and the Visual C++ x64 runtime are required. Target game build **1.0.2.1**, archive layout **930.048.020**. Other launchers are unverified. Live profiles carry track metadata and station names. Custom logos shown in the screenshots are specific to the example installation. No music, personal playlists, game or launcher is included.

## Лицензия / License

[Игровой плагин / Game plugin](plugin) — **GPL-3.0-or-later**, with third-party notices and build instructions in [plugin/README.md](plugin/README.md). Лицензия плагина не распространяется на отдельный редактор. The standalone desktop editor is distributed in binary form only. Third-party components retain their own licenses.

Неофициальный проект. This independent project is not affiliated with Rockstar Games, Take-Two Interactive or the launcher authors.
