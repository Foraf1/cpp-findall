# FindAll

Быстрый поиск файлов и папок по имени для Windows. Написан на C++ и чистом WinAPI.

![Скриншот](screenshot.png)

## Возможности
- Поиск по части имени прямо во время ввода
- Маски `*` и `?`, например `*.pdf`
- Несколько слов через пробел: найдутся имена, где есть все слова
- Кнопки «Открыть», «Показать в папке» и «Копировать путь»

## Установка
1. Скачайте `FindAll.exe` в разделе [Releases](../../releases).
2. Если Windows пишет, что не найден `VCRUNTIME140.dll` или `MSVCP140.dll`, установите
   [Visual C++ Redistributable x64](https://learn.microsoft.com/cpp/windows/latest-supported-vc-redist).

### Предупреждение SmartScreen
У программы нет цифровой подписи, поэтому Windows может показать синее окно.
Нажмите **Подробнее → Выполнить в любом случае**. SHA-256 файла указан в описании релиза.

### Зачем нужны права администратора
Чтобы читать таблицу файлов NTFS (MFT) напрямую: так индекс строится быстрее.
Программа не выходит в интернет и не изменяет ваши файлы.

## Ограничения
- Индекс строится при запуске. Новые файлы появятся в поиске после перезапуска.
- Ищет только по именам, не по содержимому.
- Съёмные и сетевые диски не индексируются.

## Сборка
Откройте `Project33.slnx` в Visual Studio 2026 с компонентом «Разработка классических приложений на C++»,
выберите **Release | x64** и соберите решение.

## English
FindAll is a fast file name search tool for Windows, written in C++ and WinAPI.
It needs administrator rights to read the NTFS Master File Table.
The app is not signed, so SmartScreen may warn you: click **More info → Run anyway**.
