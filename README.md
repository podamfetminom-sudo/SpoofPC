# SpoofPC

Фильтр класса **DiskDrive** для Windows 11 x64 (KMDF 1.33): перехватывает
запросы к дискам, логирует их и, когда включён профиль, подменяет серийник
накопителя в ответах на запросы идентичности.

Текущее состояние — **итерация 2: виртуализация серийника**. Без активного
профиля фильтр работает как раньше: распознаёт нужные IOCTL, пишет строку в
`DbgPrint` и пробрасывает запрос вниз, не меняя ни байта ответа.

## Что уже есть

| Файл | Назначение |
| --- | --- |
| `src/driver/main.c` | `DriverEntry`, `EvtDriverDeviceAdd`, канал управления профилем |
| `src/driver/diskflt.c` | верхний фильтр: очередь, перехват IOCTL, логирование, подмена |
| `src/driver/identity.c` | профиль под спинлоком, загрузка и сохранение в реестре |
| `src/driver/identity.h` | IOCTL-контракт профиля, общий для драйвера и клиента |
| `src/driver/identity_format.c` | чистые функции: серийник, поле ATA, контрольная сумма |
| `src/driver/identity_format.h` | пределы и прототипы чистого модуля |
| `src/usermode/profile.c` | команда `SpoofPC.exe profile show / on / off` |
| `src/tests/main.c` | проверки чистого модуля (проект `SpoofCoreTests`) |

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

## Виртуализация серийника

Подмена включается профилем: `SpoofPC.exe profile on [seed]`. Пока профиль
выключен, поведение побайтово прежнее — те же `DbgPrint` и неизменённые
ответы.

Подменяется один идентификатор — серийник, на обоих путях, которые видит
фильтр:

- `STORAGE_DEVICE_DESCRIPTOR` из `IOCTL_STORAGE_QUERY_PROPERTY`
  (`StorageDeviceProperty`) — строка по `SerialNumberOffset`;
- блок `IDENTIFY DEVICE` (0xEC) из `IOCTL_ATA_PASS_THROUGH(_DIRECT)` — слова
  10..19, хвост поля добивается пробелами.

Контрольная сумма IDENTIFY (`integrity word`, слово 255) считается по ACS:
младший байт — это 8-битная сумма байт 0..510 с обратным знаком, поэтому после
записи сумма байт 0..510 равна нулю по модулю 256. Старший байт — сигнатура
(`0xA5` у части дисков, `0x00` у многих SATA) — сохраняется от оригинала. Если
накопитель отдал слово 255 нулевым, контрольная сумма не реализована и блок
не трогается.

Ключ вывода — **PnP instance id** устройства, а не наблюдаемая строка и не
номер из `\Device\HarddiskN`: номер PnP присваивает при перечислении, поэтому
одна флешка в порту после перезагрузки сдвигает номера у остальных дисков, и
системный диск получил бы другой синтетический серийник. В
`EvtDevicePrepareHardware` фильтр спрашивает `DEVPKEY_Device_InstanceId`
через `WdfDeviceAllocAndQueryPropertyEx` (KMDF 1.13+): один вызов, ключ
свойства из `devpkey.h`, строка сразу в `WDFMEMORY`, после хэширования
(FNV-1a) память удаляется через `WdfObjectDelete`. Вниз при этом ничего не
отправляется: ключ отдаёт PnP-менеджер, поэтому ни таймаута на загрузке, ни
зависимости от нижнего стека не появляется.

Что в строке — зависит от шины, и это нормально: у USB-накопителя instance id
содержит настоящий серийник устройства (`USBSTOR\Disk...\4C530001...`), у
SCSI/NVMe — путь порта (`SCSI\DISK&...\4&1a2b3c&0&000000`). В первом случае
ключ следует за железом, во втором стабилен к соседним устройствам. Строка
не чистится: любое её искажение только уменьшило бы стабильность.

Оговорка: перенос SCSI-накопителя в другой порт меняет ключ, а значит и
синтетический серийник; соседняя флешка в другом порту ключ не меняет. Если
instance id получить не удалось (в лог уходит строка), ключом становится сама
наблюдаемая строка — тогда согласованность путей уже не гарантируется.

Наблюдаемая строка задаёт только длину (по тримленному значению) и алфавит,
который собирается из фактически присутствующих классов символов: есть цифры
— в алфавите `0-9`, есть буквы — `A-Z` целиком, оба класса — оба. Смешанный
серийник (`WCC4N1234567`, `ZR1ABCDE`) остаётся смешанным, цифровой остаётся
цифровым. Длина сохраняется, поэтому подмена не сдвигает соседние поля
дескриптора и не выходит за его `Size`.

Ответ остаётся нетронутым, если нет профиля, строка не найдена, нет
завершающего нуля, мало места, встретился не печатный ASCII или строка короче
4 символов; `PropertyExistsQuery` приходит с `Information == 0` и отсекается
той же проверкой размера. Правка выполняется только в completion-рутине после
`NT_SUCCESS(Params->IoStatus.Status)`, план подмены готовится в dispatch-рутине
до `WdfRequestSend`, память в completion не выделяется.

Seed и признак активности сохраняются в
`HKLM\SYSTEM\CurrentControlSet\Services\SpoofCore\Parameters` (`Seed`,
`Active`) и поднимаются в `DriverEntry`, поэтому после перезагрузки профиль
работает с тем же значением. Запись идёт только на `PASSIVE_LEVEL`; если IOCTL
пришёл на другом IRQL, подмена всё равно применяется, а сохранение
пропускается с записью в лог.

Ключ `Parameters` переживает `pnputil /delete-driver`, поэтому переустановка
наследует прежний seed и синтетический серийник возвращается прежним — это
сделано намеренно, чтобы очистка драйвера не меняла идентичность диска. Кто
хочет новый набор, удаляет ключ сам: `rollback.cmd` (и статический из архива,
и сгенерированный установщиком) делает это на шаге удаления сервиса.

Клиент канала управления — `SpoofPC.exe profile show|on [seed]|off`; коды IOCTL
(`IOCTL_DISKFLT_SET_PROFILE`, `IOCTL_DISKFLT_CLEAR_PROFILE`,
`IOCTL_DISKFLT_QUERY_PROFILE`) и раскладка профиля лежат в
`src/driver/identity.h`. SDDL канала — только SYSTEM и Administrators, поэтому
повышение прав нужно и для `profile show` (манифест exe его и так требует).

### DUID (`StorageDeviceUniqueIdProperty`)

DUID (`storduid.h`) — это пять `ULONG` заголовка и три смещения на вложенные
структуры. Серийник диска в нём один и лежит во вложенном
`STORAGE_DEVICE_DESCRIPTOR` по `StorageDeviceOffset`; его подменяет та же
функция, что и `StorageDeviceProperty`, поэтому оба пути дают одно значение
и не разъедутся при правке.

`StorageDeviceIdOffset` ведёт в `STORAGE_DEVICE_ID_DESCRIPTOR` — цепочку
`STORAGE_IDENTIFIER` из VPD 0x83. Отдельного типа «серийник» в
`STORAGE_IDENTIFIER_TYPE` нет (перечисление кончается на
`StorageIdTypeScsiNameString`), но заводские привязки там есть, поэтому
цепочка не только проверяется, но и правится:

- правила обхода: `Size` дескриптора в границах ответа, каждый
  `IdentifierSize` ненулевой и не выходит за дескриптор, `NextOffset` (от
  текущей структуры) идёт вперёд и не выходит за границы, не больше 32 шагов.
  Не сошлось — ответ уходит без изменений целиком, ни один байт не тронут;
- ASCII `StorageIdTypeVendorId` (T10 vendor ID) — 24 байта: 8 байт вендора,
  добитые пробелами, и 16 байт идентификатора. Первые 8 байт сохраняются
  всегда (вендор не меняется), хвостовые 16 заменяются тем же синтетическим
  серийником, что ушёл в дескриптор. Значение длиннее 16 байт усекается по
  16 — усечение, а не пропуск; короче — добивается пробелами. Длина
  идентификатора не меняется;
- бинарные идентификаторы (`CodeSet = Binary`: `EUI64`, `FCPHName`/NAA)
  **не трогаются**: случайные байты в NAA без совпадения с настоящим OUI
  выглядят подозрительнее родного значения.

Имена типов в коде свои (`DISKFLT_IDS_TYPE_VENDOR_ID`), а не из `ntddstor.h`:
`StorageIdTypeNAA` — это `#define` на `StorageIdTypeFCPHName`, и в одном
`switch` они дают duplicate case.

Не трогается: `DriveLayoutSignatureOffset` (подпись MBR/GPT — стадия 5);
`Version`, `Size` и `Information` не меняются, длина строки не растёт.

Пока не подменяются модель и вендор, `SCSI INQUIRY` (VPD 0x80/0x83) и SMART.

## Сборка

Требуется Visual Studio 2022. Сам WDK и Windows SDK приходят из NuGet через
`build/packages.config`, отдельно устанавливать их не нужно.

```
nuget restore build/packages.config -PackagesDirectory build/packages
msbuild build/SpoofPC.sln /p:Configuration=Release /p:Platform=x64
```

Результат — `build/bin/x64/Release/SpoofCore.sys`. Конфигурация: KMDF 1.33,
x64 Release, `/GS-`, `/guard:cf`, `/W4`.

### Проверки

В solution есть проект `SpoofCoreTests`: он собирает тот же
`src/driver/identity_format.c`, что и драйвер, и проверяет формат без загрузки
драйвера — байтовую контрольную сумму и сохранение сигнатуры, алфавит и длину
серийника, ключ устройства, отказы на плохих строках, согласованность ATA и
дескриптора.

```
build\bin\x64\Release\SpoofCoreTests.exe
```

Код возврата `0` — все проверки прошли. Гонять после каждой стадии; CI
запускает этот же exe сразу после сборки, поэтому тесты видят настоящие типы
WDK и `/W4`, а не только локальный gcc с заглушкой.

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

Инструмент читает и логирует служебные запросы к накопителям и по явно
включённому профилю подменяет серийник в ответах на запросы идентичности. Он
не скрывает своё присутствие в системе и не вмешивается в работу других
драйверов.
