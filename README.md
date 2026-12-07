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
  `IDENTIFY DEVICE` (0xEC) — серийник из слов 10..19 (смещение 0x14 в блоке
  IDENTIFY). Для `_DIRECT` серийник не читается: `DataBufferOffset` — адрес
  юзермода, ядро его не разыменовывает.

При снятии фильтра в отладочный вывод уходят счётчики обработанных запросов.

## Сборка

Требуется Visual Studio 2022. Сам WDK и Windows SDK приходят из NuGet через
`build/packages.config`, отдельно устанавливать их не нужно.

```
nuget restore build/packages.config -PackagesDirectory build/packages
msbuild build/SpoofPC.sln /p:Configuration=Release /p:Platform=x64
```

Результат — `build/bin/x64/Release/SpoofCore.sys`. Конфигурация: KMDF 1.33,
x64 Release, `/GS-`, `/guard:cf`, `/W4` с ошибкой на любое предупреждение.

Пакет для установки собирает CI (`.github/workflows/build.yml`): кладёт `.sys`
и `.inf` в `artifacts/`, генерирует каталог через `Inf2Cat`, подписывает `sys`
и `cat` самоподписанным сертификатом и выкладывает артефакт
`SpoofCore-x64-Release`.

## Установка для теста

Драйвер не подписан, поэтому нужен тестовый режим. Это штатная функция ОС:

```
bcdedit /set testsigning on
```

Перезагрузка. После неё — либо установка из INF (`.sys`, `.inf` и `.cat` в одном
каталоге):

```
rundll32 setupapi,InstallHinfSection DefaultInstall 132 .\SpoofCore.inf
```

либо вручную, если INF не нужен:

```
sc create SpoofCore type= kernel start= boot binPath= C:\SpoofPC\SpoofCore.sys
reg add "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e967-e325-11ce-bfc1-08002be10318}" /v UpperFilters /t REG_MULTI_SZ /d SpoofCore /f
```

Команда `reg add` **перезаписывает** `UpperFilters` класса `DiskDrive`. Если в
нём уже есть другие фильтры, добавьте `SpoofCore` к существующему значению
`REG_MULTI_SZ`, а не заменяйте его. INF делает это правильно: `0x00010008`
означает REG_MULTI_SZ с добавлением к существующему списку. Имя сервиса должно
совпадать с записью в `UpperFilters`.

После перезагрузки сообщения видны в DebugView (галочка *Capture Kernel*) или
в WinDbg по `DbgPrint`-каналу.

## Выгрузка

`sc stop` для PnP-фильтра обычно возвращает 1051/1052: драйвер выгружается
вместе со стеком устройства, а не по команде SCM. Чтобы снять фильтр,
уберите `SpoofCore` из `UpperFilters` и перезапустите стек диска
(`pnputil /restart-device`), либо перезагрузитесь.

## Область применения

Инструмент читает и логирует служебные запросы к накопителям. Он не подменяет
идентификаторы оборудования, не скрывает своё присутствие в системе и не
вмешивается в работу других драйверов.
