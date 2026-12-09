# Разбор 0x7B после установки v0.4.5-scsi

Документ фиксирует факты по коду и по журналу прогона. Нужен, чтобы следующая
установка не повторила ту же ошибку.

## Что произошло

1. Пакет `oem58.inf` установлен, `testsigning` включён, подпись `Valid`, хэш
   `SpoofCore.sys` совпал с релизом.
2. Гейт перед перезагрузкой проверил `DEVPKEY_Device_UpperFilters` и получил
   пустой список. Это было прочитано как «фильтра нет», и перезагрузка всё
   равно состоялась.
3. После перезагрузки — `INACCESSIBLE_BOOT_DEVICE` (0x7B).
4. Из WinRE пакет снят (`dism /remove-driver`), служба и файл удалены, реестр
   чист: в классе `UpperFilters = partmgr`, `Enum\SCSI` пуст, ключа
   `Services\SpoofCore` нет, `testsigning off`.
5. 0x7B остался. Значит текущая причина — не фильтр.

## Гейт был слепым: это дефект процедуры

`SpoofCore.inf` — extension INF с `AddFilter` и `FilterPosition = Upper`.
PnP применяет такую регистрацию из пакета при старте devnode, в значение
`UpperFilters` в реестре она не пишется. `DEVPKEY_Device_UpperFilters`
показывает только реестровое значение, поэтому пустой вывод до перезагрузки
ничего не доказывал — ни «чисто», ни «фильтр на месте».

`SpoofPC.exe install` тоже не пишет `UpperFilters`: вызова `RegSetValueEx` для
этого значения в `src/usermode/install.c` нет.

Следствие: до перезагрузки нельзя проверить, попал ли декларативный фильтр в
стек. Единственная проверка, которая что-то значит, — сама загрузка.

## Что действительно проверять до перезагрузки

```
sc query SpoofCore
pnputil /enum-devices /class DiskDrive /drivers
Get-AuthenticodeSignature C:\Windows\System32\drivers\SpoofCore.sys | Format-List Status
Get-FileHash C:\Windows\System32\drivers\SpoofCore.sys -Algorithm SHA256
(Get-Item C:\Windows\System32\Wdf01000.sys).VersionInfo.FileVersion
```

Ожидаемое: пакет виден у дисков в `enum-devices`, подпись `Valid`, хэш совпал,
`Wdf01000.sys` не старее 1.33. Пустой `UpperFilters` — норма, а не сигнал.

## Архитектурная причина 0x7B

`EvtDeviceD0Entry` отправляет вниз синхронный `IOCTL_STORAGE_QUERY_PROPERTY`
с таймаутом 1 с. В этот момент `IRP_MN_START_DEVICE` ещё в руках фильтра:
`disk.sys` ниже старт не получил и держит запрос в очереди. Поток ждёт.
Таймаут KMDF — не жёсткий потолок: после истечения отмена ещё ждёт завершения
отмены. Два диска — два последовательных `D0Entry` на пути загрузки.

Плюс отказ загрузки фильтра здесь фатален: `ErrorControl = 1` покрывает
неудачу загрузки службы, но драйвер уже перечислен в стеке devnode, и при его
отсутствии падает `IRP_MN_START_DEVICE` самого диска. Запасного пути нет.

## Требуемые правки кода

1. Убрать синхронный запрос из `EvtDeviceD0Entry`. Ленивое построение
   синтетики уже реализовано в `DiskFltEnsureSerial`, поэтому `D0Entry` может
   просто возвращать `STATUS_SUCCESS`. Порядок запросов на результат не влияет:
   значение выводится из настоящей строки и соли, а не из первой увиденной.
2. Не держать 512-байтный буфер на стеке кадра `D0Entry`; если префетч
   остаётся в другом колбэке — выделять `WdfMemoryCreate` и оборачивать в
   `WdfDeviceStopIdle` / `WdfDeviceResumeIdle`.
3. `install.c`: код 3010 (`ERROR_SUCCESS_REBOOT_REQUIRED`) — успех, а не
   ошибка. Сейчас `pnputil`, вернувший 3010, валит установку.
4. Первая установка — не на весь класс. Матчинг по `GenDisk` накрывает
   загрузочный диск; первая итерация должна ставить фильтр только на диск без
   загрузочного тома, и только после успешной загрузки расширяться до класса.

## Если система не грузится (порядок)

1. BIOS: `Advanced → Storage Configuration → SATA Mode Selection`. Экран
   `The system failed to boot several times before` означает сброс настроек.
   Заводское значение Z370 — Intel RST. Если Windows ставилась в AHCI —
   вернуть AHCI, F10, проверить загрузку.
2. Если режим уже AHCI — незавершённая транзакция servicing. WinRE, командная
   строка:

   ```
   copy C:\Windows\WinSxS\pending.xml C:\pending.bak
   ren C:\Windows\WinSxS\pending.xml pending.xml.bak
   ```

   `dism /cleanup-image /revertpendingactions` на этом файле падает с
   0x800f082f, поэтому используется переименование.
3. Дальше — `Восстановление при загрузке`, затем `bootrec /fixmbr`,
   `/fixboot`, `/rebuildbcd`.

Отсутствие `C:\Windows\ntbtlog.txt` при `bootlog Yes` подтверждает, что ядро
падает раньше инициализации драйверов: это довод в пользу SATA mode, а не
фильтра.
