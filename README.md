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

`/install` ставит пакет на все подходящие устройства: models-запись матчится по
compatible ID `GenDisk`, создаётся сервис `SpoofCore`, и он дописывается в
`UpperFilters` hardware key каждого найденного диска. После установки нужна
перезагрузка.

Диски, подключённые позже, пакет сам не накроет: у них свой hardware key.
Чтобы фильтр работал на весь класс, включая будущие диски, нужна запись в
ключ класса — см. «Вручную, без INF», пункт с `reg add`.

Проверить результат:

```
sc query SpoofCore
reg query "HKLM\SYSTEM\CurrentControlSet\Enum\SCSI" /s /v UpperFilters
```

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
`REG_MULTI_SZ`, а не заменяйте его (INF делает это правильно: `0x00010008`
означает REG_MULTI_SZ с добавлением). Имя сервиса должно совпадать с записью в
`UpperFilters`.

После перезагрузки сообщения видны в DebugView (галочка *Capture Kernel*) или
в WinDbg по `DbgPrint`-каналу.

### Удаление

```
pnputil /enum-drivers
pnputil /delete-driver oemNN.inf /uninstall /force
```

Номер `oemNN.inf` берётся из вывода `enum-drivers` (совпадение по
`Original Name: SpoofCore.inf`). Для ручной установки — `sc delete SpoofCore`
и удаление `SpoofCore` из `UpperFilters` класса.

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

3. Посмотреть и переписать список фильтров класса без `SpoofCore`, сохранив
   остальные:

   ```
   reg query "HKLM\Offline\ControlSet001\Control\Class\{4d36e967-e325-11ce-bfc1-08002be10318}" /v UpperFilters
   reg add "HKLM\Offline\ControlSet001\Control\Class\{4d36e967-e325-11ce-bfc1-08002be10318}" /v UpperFilters /t REG_MULTI_SZ /d "<остальные>" /f
   ```

   Несколько значений в `REG_MULTI_SZ` разделяются `\0`, например
   `/d "partmgr\0fvevol"`. Если фильтров не осталось, значение удаляется:
   `reg delete "<тот же ключ>" /v UpperFilters /f`.

4. Если фильтр ставился пакетом, он записан ещё и в hardware key каждого диска.
   Найти и переписать так же:

   ```
   reg query "HKLM\Offline\ControlSet001\Enum\SCSI" /s /v UpperFilters
   reg add "<ключ устройства>" /v UpperFilters /t REG_MULTI_SZ /d "<остальные>" /f
   ```

5. На всякий случай перевести сервис в disabled (`4`), чтобы он не поднялся до
   исправления ключей:

   ```
   reg add "HKLM\Offline\ControlSet001\Services\SpoofCore" /v Start /t REG_DWORD /d 4 /f
   ```

6. Выгрузить куст и перезагрузиться:

   ```
   reg unload HKLM\Offline
   wpeutil reboot
   ```

## Область применения

Инструмент читает и логирует служебные запросы к накопителям. Он не подменяет
идентификаторы оборудования, не скрывает своё присутствие в системе и не
вмешивается в работу других драйверов.
