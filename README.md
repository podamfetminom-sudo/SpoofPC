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

Требуется Visual Studio 2022 и WDK 10.0.26100.

Файлы проекта (`.sln`/`.vcxproj`) и CI в репозиторий пока не добавлены — они
появятся отдельной итерацией. До этого драйвер собирается вручную: проект
типа **KMDF Driver, Empty (KMDF)**, платформа x64, Configuration Release,
`WindowsTargetPlatformVersion = 10.0.26100.0`, `KMDF_VERSION = 1.33`,
дополнительно `/GS-` и `/guard:cf`. Оба `.c` из `src/driver` добавляются в
проект.

## Установка для теста

Драйвер не подписан, поэтому нужен тестовый режим. Это штатная функция ОС:

```
bcdedit /set testsigning on
```

Перезагрузка. После неё:

```
sc create DiskFlt type= kernel start= demand binPath= C:\SpoofPC\DiskFlt.sys
reg add "HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e967-e325-11ce-bfc1-08002be10318}" /v UpperFilters /t REG_MULTI_SZ /d DiskFlt /f
```

Команда `reg add` **перезаписывает** `UpperFilters` класса `DiskDrive`. Если в
нём уже есть другие фильтры, добавьте `DiskFlt` к существующему значению
`REG_MULTI_SZ`, а не заменяйте его. Имя сервиса должно совпадать с записью в
`UpperFilters`.

После перезагрузки сообщения видны в DebugView (галочка *Capture Kernel*) или
в WinDbg по `DbgPrint`-каналу.

## Выгрузка

`sc stop` для PnP-фильтра обычно возвращает 1051/1052: драйвер выгружается
вместе со стеком устройства, а не по команде SCM. Чтобы снять фильтр,
уберите `DiskFlt` из `UpperFilters` и перезапустите стек диска
(`pnputil /restart-device`), либо перезагрузитесь.

## Область применения

Инструмент читает и логирует служебные запросы к накопителям. Он не подменяет
идентификаторы оборудования, не скрывает своё присутствие в системе и не
вмешивается в работу других драйверов.
