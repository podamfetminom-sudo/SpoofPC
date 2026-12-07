# SpoofPC

Фильтр класса **DiskDrive** для Windows 11 x64 (KMDF 1.33): перехватывает и
логирует запросы к дискам, показывая, что именно читают приложения и сервисы
через документированные IOCTL.

Текущее состояние — **итерация 1: только чтение**. Фильтр не изменяет ни
запросы, ни ответы: он распознаёт нужные IOCTL, пишет строку в `DbgPrint` и
пробрасывает запрос вниз без изменений.

## Что уже есть

| Файл | Назначение |
| --- | --- |
| `src/driver/main.c` | `DriverEntry`, регистрация `EvtDriverDeviceAdd` |
| `src/driver/diskflt.c` | верхний фильтр: очередь, перехват IOCTL, логирование |

Логируются:

- `IOCTL_STORAGE_QUERY_PROPERTY` — `PropertyId`, `QueryType`, длины буферов,
  `Version`/`Size` ответного дескриптора и `SerialNumberOffset` со строкой
  серийника;
- `IOCTL_ATA_PASS_THROUGH` и `IOCTL_ATA_PASS_THROUGH_DIRECT` — `Length`,
  `AtaFlags`, код ATA-команды, `DataTransferLength`, `DataBufferOffset`, а для
  `IDENTIFY DEVICE` (0xEC) — серийник из слов 10..19 блока IDENTIFY:
  - `_BUFFERED`: смещение 0x14 от начала структуры в системном буфере;
  - `_DIRECT`: смещение 0x14 от начала MDL запроса, если он передан и покрывает
    минимум 0x14 + 20 байт. Без MDL серийник не читается: `DataBufferOffset`
    остаётся адресом юзермода.

При снятии фильтра в отладочный вывод уходят счётчики обработанных запросов.

## Сборка

Требуется Visual Studio 2022. Сам WDK и Windows SDK приходят из NuGet через
`build/packages.config`, отдельно устанавливать их не нужно.

```
nuget restore build/packages.config -PackagesDirectory build/packages
msbuild build/SpoofPC.sln /p:Configuration=Release /p:Platform=x64
```

Результат — `build/bin/x64/Release/SpoofCore.sys`. Конфигурация: KMDF 1.33,
x64 Release, `/GS-`, `/guard:cf`, `/W4`.

Пакет для установки собирает CI (`.github/workflows/build.yml`): кладёт `.sys`
и `.inf` в `artifacts/`, генерирует каталог через `Inf2Cat`, подписывает `sys`
и `cat` самоподписанным сертификатом и выкладывает артефакт
`SpoofCore-x64-Release`.

## Установка

Драйвер не подписан, поэтому нужен тестовый режим. Это штатная функция ОС:

```
bcdedit /set testsigning on
```

Перезагрузка. Дальше `.sys`, `.inf` и `.cat` лежат рядом, консоль — от
администратора:

```
pnputil /add-driver SpoofCore.inf /install
```

Пакет — **extension INF**: `Class = Extension`, свой `ExtensionId`. PnP
применяет его поверх базового драйвера диска, то есть `disk.sys` остаётся
function driver, а `SpoofCore` регистрируется верхним фильтром декларативно
(`AddFilter` + `FilterPosition = Upper`), без записи в `UpperFilters`. Матчинг
идёт по compatible ID `GenDisk`, поэтому расширение применяется ко всему классу
дисков, включая подключённые позже.

После установки — перезагрузка. Проверить:

```
pnputil /enum-drivers
sc query SpoofCore
```

В `enum-drivers` пакет виден в классе `Extension` (`Original Name:
SpoofCore.inf`).

### Вручную, без INF

```
copy SpoofCore.sys %SystemRoot%\System32\drivers\
sc create SpoofCore type= kernel start= system binPath= System32\drivers\SpoofCore.sys
reg add "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e967-e325-11ce-bfc1-08002be10318}" /v UpperFilters /t REG_MULTI_SZ /d SpoofCore /f
```

`start= system`: фильтр должен попасть в стек до монтирования томов, а файл
обязан лежать именно в `System32\drivers` — загрузчик ищет драйверы с
system/boot-стартом там, поэтому `.sys` копируется до `sc create`.

`reg add` **перезаписывает** `UpperFilters` класса `DiskDrive`. Если в нём уже
есть другие фильтры, добавьте `SpoofCore` к существующему значению
`REG_MULTI_SZ`, а не заменяйте его. Имя сервиса должно совпадать с записью в
`UpperFilters`. Это единственный путь, который пишет `UpperFilters`: пакет из
INF регистрирует фильтр декларативно и ключ не трогает.

После перезагрузки сообщения видны в DebugView (галочка *Capture Kernel*) или
в WinDbg по `DbgPrint`-каналу.

### Удаление

```
pnputil /enum-drivers
pnputil /delete-driver oemNN.inf /uninstall /force
```

`oemNN.inf` берётся из вывода `enum-drivers` по строке
`Original Name: SpoofCore.inf`. Удаление пакета убирает и декларативную
регистрацию фильтра. Для ручной установки — `sc delete SpoofCore`, удаление
`SpoofCore` из `UpperFilters` класса и `SpoofCore.sys` из `System32\drivers`.

`sc stop` для PnP-фильтра обычно возвращает 1051/1052: драйвер выгружается
вместе со стеком устройства, а не по команде SCM.

## Если система не грузится

Фильтр стоит в стеке диска, поэтому ошибка в нём блокирует загрузку. Лечится
из WinRE: *Дополнительные параметры → Командная строка*.

1. Определить букву системного диска — в WinRE она часто не `C:`:

   ```
   diskpart
   list volume
   exit
   ```

2. Загрузить офлайн-куст SYSTEM (дальше `C:` — буква из шага 1):

   ```
   reg load HKLM\Offline C:\Windows\System32\config\SYSTEM
   reg query HKLM\Offline\Select /v Default
   ```

   `Default` обычно равен `1`, то есть нужен `ControlSet001`.

3. Если фильтр ставился пакетом — снять сам пакет, это убирает и
   декларативную регистрацию фильтра:

   ```
   dism /image:C:\ /get-drivers
   dism /image:C:\ /remove-driver /driver:oemNN.inf
   ```

4. При ручной установке фильтр записан в `UpperFilters` класса. Посмотреть и
   переписать список без `SpoofCore`, сохранив остальные:

   ```
   reg query "HKLM\Offline\ControlSet001\Control\Class\{4d36e967-e325-11ce-bfc1-08002be10318}" /v UpperFilters
   reg add "HKLM\Offline\ControlSet001\Control\Class\{4d36e967-e325-11ce-bfc1-08002be10318}" /v UpperFilters /t REG_MULTI_SZ /d "<остальные>" /f
   ```

   Несколько значений в `REG_MULTI_SZ` разделяются `\0`, например
   `/d "partmgr\0fvevol"`. Если фильтров не осталось, значение удаляется:
   `reg delete "<тот же ключ>" /v UpperFilters /f`.

5. Тогда же стоит проверить hardware key дисков — при ручной установке через
   `devcon`/`AddReg` фильтр мог попасть и туда:

   ```
   reg query "HKLM\Offline\ControlSet001\Enum\SCSI" /s /v UpperFilters
   reg add "<ключ устройства>" /v UpperFilters /t REG_MULTI_SZ /d "<остальные>" /f
   ```

6. Дополнительно можно отключить сам сервис (`4`), но это не заменяет шаги 3–5:
   при живой регистрации фильтра отключённый сервис оставит диск с ошибкой.

   ```
   reg add "HKLM\Offline\ControlSet001\Services\SpoofCore" /v Start /t REG_DWORD /d 4 /f
   ```

7. Выгрузить куст и перезагрузиться:

   ```
   reg unload HKLM\Offline
   wpeutil reboot
   ```

## Область применения

Инструмент читает и логирует служебные запросы к накопителям. Он не подменяет
идентификаторы оборудования, не скрывает своё присутствие в системе и не
вмешивается в работу других драйверов.


## Read-only Event Pipeline

Фильтр публикует наблюдения перехваченных IOCTL_STORAGE_QUERY_PROPERTY, IOCTL_ATA_PASS_THROUGH и IOCTL_ATA_PASS_THROUGH_DIRECT в ограниченную кольцевую очередь ядра (512 записей). Запросы и ответы не изменяются.

Control device доступен как `\\\\.\\SpoofCoreCtl`. Поддерживаются только read-only операции:

- `SPOOF_IOCTL_QUERY_EVENTS` — порция событий после sequence;
- `SPOOF_IOCTL_GET_STATS` — счётчики записанных и потерянных событий.

Пример просмотра:

```text
SpoofPC.exe events
```

Команда печатает время, sequence, PID/TID (если доступны), IOCTL, тип источника, NTSTATUS, размер результата и найденный серийный номер. Версия ABI проверяется драйвером; несовместимая версия отклоняется. Пустая очередь возвращает успешный пустой результат.

Ограничения: мониторятся только перечисленные IOCTL, которые проходят через этот верхний фильтр. Системные и асинхронные запросы могут не иметь достоверного пользовательского инициатора; подмена идентификаторов и изменение ответов не реализованы.
