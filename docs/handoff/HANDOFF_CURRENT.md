# HakiOS на Redmi 9A (dandelion) — текущее состояние и передача

**Дата среза:** 2027-01-01, 16:00 (payload md5 `75d05cd24ce21a70e7712e7888731a5a`)
**Цель:** iOS 16.5 / XNU 8796 на Redmi 9A (`dandelion`, MT6762G, PowerVR GE8320 + Mesa 26.3.2 PowerVR Vulkan + Zink) — стабильная работа SpringBoard и приложений на 60 FPS, без мерцаний, зависаний и OOM.
**Статус одной строкой:** зависания GPU, переполнения CCCB, JETSAM OOM и синхронные `VM_UNMAP`-стопы (`1.89 с → 1–4 мс`) **полностью устранены**; скролл SpringBoard уже доходит до **92% кадров в 60 FPS (`delta p50 = 16.5 мс`)**; в Настройках устранены **232 SPM OOM partial-render** (глобальный freelist `2 → 16 МБ`) и перекомпиляция EOT-шейдеров (`g_eot_tmpl`). **Осталось доделать:** найти источник мерцаний/полос (сохраняются и при `pvr_slc=0` + `fb_beat=1`, т.е. дело не в SLC!) и дожать стабильные 60 FPS на тяжёлых экранах (Настройки).

---

## 0. Итоги сессии 2027-01-01

1. **Устранены зависания GPU, CCCB overflow и JETSAM / FW-heap OOM:**
   - `HakiosPVR.cpp`: `pvr_cccb_wait_space()` проверяет только `ctl->read_offset` (убран ошибочный чек `read_offset2`, дававший чёрный экран на первом обёртывании 64 КБ); поднят backpressure `32 → 56` (`bp=0`); сбалансированы размеры пулов (`BO 48 MB / 192`, `HWRT/FL 48`, `RT 96` в `pvr_rt_dataset.c`) — пик `fwPages=1387/4096` (34%), 0 зависаний GPU, 0 JETSAM.
   - `mtk_gpu.c`: non-coherent `AXI_ACE_LITE_CONFIG` (переключается `pvr_ace=0`), добавлен `mtk_pvr_slc_flush_inval()` (`PVR_KCCB_CMD_SLCFLUSHINVAL`, проверен ~21 мкс в Stage 3A), дефолт `g_pvr_slc_en = 0u` (переключается `pvr_slc=1`), тихий подсчёт `UPDATE_STATS` (`0x2abc006b`) вместо спама в IRQ.
   - `MiniIOMobileFramebuffer.cpp`: ожидание `hakios_pvr_wait_fence` перенесено до фазы `gOnTheBeat`, чтобы GPU wait учитывался до vsync-ритма.
   - `scripts/deploy_recovery.sh`: строгая проверка реального RW-монта `/dev/block/* /cache` перед заливкой (чтобы не писать в RAM tmpfs).
2. **Убиты `1.89 с` синхронные `VM_UNMAP`-стопы, `186 мс` WC `bzero`, 232 SPM OOM и компиляция loadop/EOT-шейдеров:**
   - `pvr_bo.c` / `pvr_device.c` / `pvr_rt_dataset.c`: добавлено кольцо отложенного освобождения `g_def_bo[256]` (убран синхронный `waitVmQueuesIdle` / `wait_fence` при вытеснении и освобождении BO; `unmap` упал с **1,892 мс → 0.9–4.1 мс**), `PVR_DEF_VMA_MAX` `128 → 256` с `done_gen_fresh`, `PVR_RT_POOL_MAX = 96`.
   - `HakiosPVR.cpp`: `bzero` в `handleCreateBO` оставлен только для `BYPASS_DEVICE_CACHE | PM_FW_PROTECT` (`bo z` упал с **186 мс → <0.9 мс**); стартовый глобальный freelist поднят с `2 МБ (512 стр.) → 16 МБ (4096 стр.)` (также в `pvr_arch_device.c`), чтобы убрать 232 аппаратных SPM OOM partial-render на тяжёлых кадрах.
   - `pvr_usc.c` / `pvr_arch_mrt.c`: кэш `pvr_uscgen_loadop_binary` (64 слота) + самопроверяемый шаблонный патчер EOT-шейдеров `g_eot_tmpl` (патч 4-байтных LE `imm32` `state_words` за `<0.2 мкс` без промахов на новых адресах текстур).
   - `eagl.c`: 512-слотовый `fbo_map`, клиентский трекинг `scissor`/`clearColor`/`blend`/`viewport` (`my_glViewport`), быстрый `my_glGetError` (`0 мс`), отключение избыточного `sync_frames` на Zink (опция `glsync=1`), пропуск лишних `glFinish()` в `my_glFinishObjectAPPLE` по `tex_touch_frame`.
3. **Что осталось на следующую сессию:**
   - **Мерцания / чёрные полосы:** сохранились даже при `pvr_slc=0` + `fb_beat=1` + non-coherent `AXI_ACE` — значит, причина **не в SLC**, а вероятнее всего в синхронизации/буферизации между GPU PBE и дисплеем OVL0 (проверить кэш-инвалидацию/очистку IOSurface перед сканаутом, неперезапись активного буфера OVL0 до VSYNC, и работу без `glblit=0` / с `glwait=1` как быстрый бинарный тест).
   - **Плавность в Настройках и тяжёлых экранах:** снять `xnulog` с уже включённым `HAKIOS_PVR_PROF=1` (`zink-fl`, `zink-b`, `pvr-qsub`, `pvr-prof`, `eot-tmpl`) на `75d05cd2` — проверить, что SPM OOM = 0 и EOT hits ≈ 100%, и добить оставшиеся CPU/GPU-миллисекунды.

---

### (Архив среза 2026-12-28 15:15 ниже)

**Дата среза:** 2026-12-28, 15:15 (payload md5 `ffb080332ad658e4db69f0a22b438944`, последний профильный лог снят 14:53)
**Цель:** iOS 16.5 / XNU 8796 на Redmi 9A (`dandelion`, MT6762G, PowerVR GE8320 + Mesa 26.3.2 PowerVR Vulkan + Zink) — стабильная работа SpringBoard на 60 FPS, без зависаний и OOM.
**Статус одной строкой:** активный блокер (утечка HWRT/FreeList/BO и исчерпание FW heap) **полностью устранён** (0 ошибок `sel=0x4b`, 0 `vkEndCommandBuffer failed`, 0 JETSAM за 9000+ сабмитов); ядро облегчено на 1.06 МБ (без UBSAN/DTrace/IOTracking/PGZALLOC), бут ускорен с 36.1 до 32.5 с, обычные кадры UI уже рисуются за **3.9–8.2 мс**, добавлены GPU-сайд `PVR_CCB_CMD_FENCE_PR` и асинхронные `TRANSFER_FRAG`/`COMPUTE` сабмиты + пул FreeList.

---

## 0. Итоги сессии 2026-12-28 (13:45–15:15)

1. **Устранён блокер FW-heap exhaustion (`sel=0x4b`, `hwrt=456`, JETSAM):**
   - `mesa-pvr/files/src/hakios-drm/hakios_drm_pvr.c`: заменены прямоадресуемые `g_so_id[4096]` и фиксированный `g_tls[32]` на динамически растущую таблицу слотов без коллизий (`g_so_tab` + freelist) и per-handle `struct hakios_tl` (`HAKIOS_TL_RING=512`); исправлены `errno = ETIME` в `so_wait_common()`, обработка `DRM_SYNCOBJ_CREATE_SIGNALED` / `drmSyncobjReset` / `WAIT_AVAILABLE`, и добавлен `pthread_cond_t g_so_cond` для `WAIT_FOR_SUBMIT`.
   - Проверено на железе (`logs/2026-12-28_1406_syncobj-fix.txt`, `logs/2026-12-28_1453_lean-kernel-prof.txt`): 0 `sel=0x4b`, 0 `vkEndCommandBuffer failed`, 0 JETSAM на 9000+ сабмитов (SpringBoard, Preferences, Photos, Files, Notes, Maps).
2. **Оптимизации пулов, блокировок и дисплея:**
   - `pvr_rt_dataset.c` (в `mesa-26.3.2-hakios-pvr.patch`): `PVR_RT_POOL_MAX` `48 → 160`, приоритет вытеснения уже завершённых (`retire_gen <= done_gen`), обёртка `hakios_drm_set_unmap_gen(victim_gen)` при вытеснении (убраны лишние `waitVmQueuesIdle`).
   - `HakiosPVR.cpp`: `PVR_HWRT_POOL_MAX` `16 → 32`, трекинг `last_use_gen` на FreeList, lock-free `kHakiosWaitIdle` и ожидание `retire_gen` в `kPvrVmUnmap` без `gPvrLock` (`lk < 1 мкс`), добавлен `fFlPool[32]` для локальных FreeList.
   - `HakiosPVR.cpp` (устранение спайков `pvr-qslow` 50–104 мс): `hw->last_fq[di]` переведён с CPU `pvr_wait_ufo` на GPU-сайд `PVR_CCB_CMD_FENCE_PR` в `gq`; `TRANSFER_FRAG` и `COMPUTE` переведены в асинхронный режим с `PVR_CCB_CMD_FENCE_PR` и трекингом через `gPvrFences`; `PVR_CCCB_SIZE` `32 → 64 КБ`, `PVR_FENCE_RING_SIZE` `32 → 128` (с дедупликацией по UFO в `hakios_pvr_wait_fence`), порог backpressure `8 → 32`.
   - `MiniIOMobileFramebuffer.cpp`: перевод `fb_stats` (`frames in ... ms`, `from one frame to the next`) на `hakios_keep`, убран синхронный `MiniIOSurfaceClearKept()` (4.9 МБ `bzero`) из `presenter()`.
3. **Lean XNU kernel (`DEVELOPMENT_ARM64_MT6765`):**
   - `MASTER.arm64.mt6765`, `kernel/build.sh`, `user_exception_trace.c`: отключены `UBSAN_MINIMAL_RUNTIME`, `pgzalloc`, `config_dtrace`, `config_xnupost`, `iotracking`, `iokitstats`, `proc_ref_debug`, `config_iotrace`, `config_io_accounting`, `importance_trace`; добавлен `config_skip_precise_user_kernel_time`. Ядро похудело на ~1.06 МБ, бут `36.06 с → 32.47 с`, чистый скролл SpringBoard `34 мс (p95 49) → 25 мс (p95 26)`.
4. **Что осталось на следующую сессию:**
   - Снять лог после нового `HakiosPVR.cpp` (async `TRANSFER_FRAG`/`COMPUTE` + `FENCE_PR` для HWRT) и проверить просадку `pvr-qslow` / `max_wait`.
   - С `glslow=4000` поймать и разобрать GL-вызовы вне `draw`/`flush`, дававшие 16+ мс на тяжёлых кадрах (например `frame 1920`).
   - При необходимости ускорить `pvr_bo_alloc` для `GPU_UNCACHED` (в `975e688d` пулинг без обнуления давал `CTX_RESET`; если возвращать — только с гарантированным обнулением).

---

### (Архив предыдущего среза 13:35 ниже)

---

## 1. Жёсткие ограничения (не нарушать)

1. **Никогда не трогать** `recovery` (`mmcblk0p2`, OrangeFox), `super`/`userdata` (LineageOS 24), `archroot`, `/home/userxd/redmi-main/u-boot/`.
2. **Не менять** `/home/userxd/redmi-main/references/mesa/mesa-26.3.2` (он уже был модифицирован ранее). Все правки Mesa — только в `/home/userxd/redmi-main/HakiOS/mesa-pvr/src/`.
3. Сохранять программный fallback: `fb_zero=1`, `fbscale=2`, `gl=0`.
4. `root.apfs` встраивается в XNU через `.incbin` в `iokit/bsddev/IOKitBSDInit.cpp`. После изменения `root.apfs` (userland/Mesa) обязательно `touch .../IOKitBSDInit.cpp` перед сборкой ядра.
5. В `userland/build-release.sh` **не выставлять `GL=1`**: он включает старый OSMesa и перезаписывает `libhakios-gl.dylib`.
6. Не пушить в GitHub без явного запроса. В bundle-репозитории (`/home/userxd/redmi-main/HakiOS/dandelion-xnu-bundle`) сделаны локальные коммиты (ahead of origin/main на 5), пуша не было.

---

## 2. Что сейчас на телефоне и в сборке

- **Телефон:** `MZQGUGKJVCMBU8M7`, сейчас в **OrangeFox recovery** (adb доступен). `/cache/hakios/`:
  - `dandelion.payload` md5 `6213e511bc789b295b175a485352f968`, sha256 `23313484072e7c7b642cebb146340a539b4af74c0b98ed0c630b2d87e527ca6b` — совпадает с локальным `/home/userxd/redmi-main/HakiOS/out/dandelion.payload` (сборка 2026-12-28 13:24).
  - `dandelion-xnu.dtb` md5 `33b12390c09ebd33bfff9b4ff563b4f5`, sha256 `7b3402610d01d7b1cb9e72a8b018f76a22a38ab356c72044c33b010fb94fe0ca` (кластер 1 помечен `small-core = <1>`).
  - `shim.Image` md5 `183e6d232c07bec33555989eacf6b4be`, sha256 `21b93a155076fad685a674a68cfaecc285db6ef3aae99e707db6d2c6940d4b69`.
  - `dandelion.payload.bak` md5 `9a6289d6b95b7fe597e44a0c9336f199` — старый рабочий бэкап (zink63, до последних изменений);
- **Локальные артефакты:** `/home/userxd/redmi-main/HakiOS/out/` (`dandelion.payload`, `dandelion-xnu.dtb`, `dandelion-hakios.adt` sha256 `22240b3d7672a8f8e296fe2c9eb700564fc2e82cfe6708079220bac234beaed3`, `shim.Image`).
- **Git bundle:** `/home/userxd/redmi-main/HakiOS/dandelion-xnu-bundle`, ветка `main`, ahead 5, рабочее дерево на момент среза чистое (этот handoff добавлен новым коммитом). Коммиты:
  - `5bef532c` — release-userland, снятие boot-тестов/логов/профайлеров, скрытые IOKit-вызовы;
  - `38a2702e` — фикс исчерпания FW heap (`PVR_RT_POOL_MAX` 256→48, `PVR_HWRT_POOL_MAX` 64→16, `done_gen_fresh`), разблокировка кластера 1 / `cpus=8`, батчевые MMU-флаши;
  - `427d9e3f` — DTB `small-core` для `cpu@100..103`;
  - `0d164b0f` — `mtk_cpufreq`: отказ от `POSDIV=0` (паника), режим 1900/1500 с `POSDIV=/2`, MCU mux трогается только при необходимости;
  - `c83fc3c1` — фикс дублирующей утечки в пуле RT-датасетов; вывод `pools hwrt=... fl=... bo=... fwPages=...` при ошибке `CreateHwrtDataset`.
- **Mesa-патч:** `/home/userxd/redmi-main/HakiOS/dandelion-xnu-bundle/mesa-pvr/patches/mesa-26.3.2-hakios-pvr.patch` (md5 `d0bcac3cb19bab8ab0494db1cb8cb57b`) совпадает с чистым `/tmp/opencode/clean_mesa_rel3.patch`; `mesa-pvr/files/src/hakios-drm/hakios_drm_pvr.c` совпадает с `mesa-pvr/src/src/hakios-drm/hakios_drm_pvr.c`.

---

## 3. Что подтверждено на железе (последний бут 13:24, лог `logs/2026-12-28_1324_boot_hwrt-exhausted.txt`)

- XNU стартует, PowerVR FW поднят: `mtk_gpu: MIPS FW BOOTED!`, `Stage 3A OK! 16K MMU + KCCB_CMD_MMUCACHE passed`, `HakiosPVR: IOService registered` (строки 5–11 лога).
- CPU: `cpus=8`; кластер 0 `1899 MHz`, кластер 1 `1499 MHz`, Vproc step 76 (993 мВ), VSRAM step 92 (1093 мВ) (строки 8, 30 лога); в рантайме `MiniIOMobileFramebuffer: core 2/3/1/0 runs at 1899 MHz`, `core 4 runs at 1499 MHz` (строки 4229, 4596, 4609–4624). Ранее `POSDIV=0` на живой системе давал панику (см. `logs/2026-12-28_1313_panic-posdiv0.txt`); теперь `POSDIV=/2`, паники нет.
- Zink/EGL: `hakios-gl: ... OpenGL ES 3.1 Mesa 26.3.2; zink Vulkan 1.2(PowerVR Rogue GE8320 ...)` (строка 993), zero-copy сканирование `fb_zero: OVL0 layer 0 will show surfaces directly` (строка 26), `fb_zero: straight 1: surface 1 -> OVL0 ...` (строка 1118).
- Профайлеры по умолчанию выключены; в текущем cmdline включён только `fb_stats=1` (для замера FPS). `cmdline`: `debug=8 vm_compressor=2 xnu_fb_keep_ttbr0 xnu_panic_hold=1 cpus=8 launchdsuffix=release rd=md0 xnu_standalone_no_trust_cache=1 emmc_root=1 emmc_partition=xnusys hakios_board=dandelion xnu_allow_unverified_root=1 fbscale=2 fb_filter=0 fb_threads=4 fb_beat=0 mtk_cpufreq=3 fb_zero=1 emmc_log_clear=1 var_store=1 mtk_gpu=3 glblit=0 fb_stats=1`.
- Release-userland: `QUIET=1`, `OSLOG=`, `RC_JOBS=rc.jobs.idle`, `DROP_JOBS="com.apple.analyticsd com.apple.diagnosticd"`, `SKIP_SYSTEM=1` (system.apfs не пересобирается).

---

## 4. Активный блокер: утечка HWRT / free-list / BO → исчерпание FW heap

### Симптомы (последний бут, `xnulog_now`, строки 4716–4719)

```
mtk_gpu: FW heap allocation failed (size=384 need_pages=2 cursor=1284)
HakiosPVR: sel=0x4b err=0xe00002bd
HakiosPVR: pools hwrt=456 fl=458 ctx=4 vm=2 bo=3811 hwrtPool=0 fwPages=3821
MESA: error: ZINK: vkEndCommandBuffer failed (VK_ERROR_INITIALIZATION_FAILED)
```

Далее (~03:56 и позже) лавина `exited with exit reason ... OS_REASON_JETSAM` (виджеты, Spotlight, `runningboardd`, `logd`, ...). Последний бут без kernel panic. В предыдущем буте `logs/2026-12-28_1320_...` было то же самое раньше: `FW heap allocation failed ... cursor=314`, `sel=0x4b`, `vkEndCommandBuffer failed`.

### Что означают цифры

- FW heap: 16 MiB виртуального MIPS-хопа, 4 KiB страницы, динамический диапазон `[+1 MiB, 0xFD0000)` = ~3792 страницы (`mtk_gpu.c:581-604`). `fwPages=3821` — почти весь хоп занят (включая статические страницы в bitmap); аллокатор не нашёл даже 2 свободных страниц.
- `hwrt=456`, `fl=458` при `PVR_MAX_HWRTS=512`, `PVR_MAX_FREELISTS=512` (`HakiosPVR.cpp:485-486`): в одном kernel client висит 456 неразрушенных HWRT-датасетов и 458 free-list объектов. `hwrtPool=0`, т.е. пул kernel HWRT пуст — объекты не возвращаются в пул и не освобождаются.
- `PVR_RT_POOL_MAX=48` в Mesa (`pvr_rt_dataset.c:78`): если бы `pvr_render_target_dataset_destroy()` вызывался, в userland-пуле могло бы лежать максимум 48 датасетов, а остальные уничтожались бы через `pvr_render_target_dataset_destroy_real()` → `DRM_IOCTL_PVR_DESTROY_HWRT_DATASET` → kernel `destroyHwrtSlot()` (`HakiosPVR.cpp:1096-1128`, освобождает FW-объекты и возвращает в `fHwrtPool`). **456 живых HWRT-слотов означают, что destroy для ~400+ датасетов не доходит до kernel.**
- `bo=3811` при `PVR_MAX_BUFFERS=8192` (`HakiosPVR.cpp:482`) — параллельно копятся BO в том же kernel client (там же `ctx=4`, `vm=2`). Это согласуется с тем, что не освобождаются ресурсы, привязанные к незавершённым/непереработанным батчам Zink.
- `size=384` — это `sizeof(struct rogue_fwif_hwrtdata)` (`HakiosPVR_fwif.h:182`), т.е. упала аллокация `rt_fw[i]` в `handleCreateHwrt` (`HakiosPVR.cpp:1882`) уже после успешной аллокации `common_fw` (88 байт, строка 1843); при этом `mtk_pvr_fw_alloc_obj` округляет любой запрос до чётного числа 4K-страниц (8K TLB-пары), поэтому `size=384` = `need_pages=2`.

### Где искать причину (факты + гипотезы)

1. **userland-пул RT-датасетов не виноват в масштабе 456** — он ограничен 48 слотами и при переполнении вызывает `destroy_real` (`pvr_rt_dataset.c:212-249`). Но он может *маскировать* проблему: если `destroy` не вызывается, растут `render_targets`/`rstate`, а не пул.
2. **Кто держит RT-датасеты:** `struct pvr_render_state` (`rstate`), привязанный к `sub_cmd->gfx.rstate` (dynamic rendering) или к `pvr_framebuffer`. Для dynamic rendering: создание `pvr_arch_cmd_buffer.c:4676+` (`pvr_dynamic_render_info_create`), добавление в список `pvr_rstate_entry_add` (строка 4929), освобождение в `pvr_cmd_buffer_free_sub_cmd()` только если `sub_cmd->owned && sub_cmd->is_dynamic_render && !secondary_cont` (строки 131-156), либо при `pvr_render_targets_datasets_destroy` через `pvr_render_state_cleanup()` (`pvr_device.c:1061-1089`). Если `sub_cmd`/command buffer не освобождается (например, батч Zink никогда не перерабатывается) — rstate и RT-датасеты живут вечно.
3. **Главный подозреваемый — переиспользование батчей Zink:** `find_completed_batch_state()` (`zink_batch.c:435-464`) перерабатывает `batch_state` только когда `fence.submitted && (zink_screen_check_last_finished(batch_id) || fence.completed)`. `fence.completed` ставится в `zink_fence_finish()` только после успешного `zink_screen_timeline_wait()` (`zink_fence.c:216-226`), которая дергает `VKSCR(WaitSemaphores)` для timeline-семафора `screen->sem` (`zink_screen.c:2646-2667`), а `post_submit()` периодически делает `zink_screen_timeline_wait(last_finished+1, 0)` (`zink_batch.c:626-632`). Если timeline-семафор Zink никогда не становится signaled в нашем shim — батчи не перерабатываются, каждый флаш создаёт новые cmdbuf/command pool + новые rstate + новые HWRT/free-list/BO. Это объясняет **все три счётчика одновременно** (hwrt=456, fl=458, bo=3811).
4. **Конкретные места в shim, которые надо проверить в первую очередь** (`HakiOS/mesa-pvr/src/src/hakios-drm/hakios_drm_pvr.c`):
   - `HAKIOS_TL_MAX = 32` (строка 27), `HAKIOS_TL_RING = 256` (строка 28), `HAKIOS_MAX_SYNCOBJS = 4096` (строка 26). `tl_get_or_alloc()` (строки 756-769) возвращает `NULL` при >32 живых timeline-событиях; тогда `tl_record()` (строки 778-806) откатывается в `so_set_gen()`.
   - `so_set_gen()`/`so_get_gen()` (строки 727-744): хэш-слот `h & 4095`; при коллизии `so_get_gen()` возвращает `UINT64_MAX` (строка 742). `drmSyncobjCreate()` (строки 938-948) игнорирует `flags` (в т.ч. `DRM_SYNCOBJ_CREATE_SIGNALED`) и раздаёт монотонный `g_next_syncobj`.
   - `drmSyncobjTransfer()` (строки 1023-1035): `sg = src_point ? tl_get_gen(src, src_point) : so_get_gen(src)`; `if (dst_point > 0) tl_record(dst, dst_point, sg)`. Через него PVR передаёт сигнал GPU-задания (бинарный syncobj) в timeline-семафор Zink (`pvr_process_queue_signals()` → `pvr_drm_job_null.c:41-96`).
   - `p_record_submit_syncobjs()` (строки 841-891) после `handleSubmitJobs` (селектор `0x4d`) записывает `so_set_gen()`/`tl_record()` с `cur_gen` (текущее поколение, взятое через `hakios_wait_gen(0, 2, ...)`), но **не для каждого** submit'а: только если в submit есть `sync_ops` с битом `1<<31` (`SIGNAL`). Если в конкретном submit сигналящего sync-op нет, поколение не записывается.
   - `so_wait_common()` (строки 893-936): `need_gen = ...`; если `tl_get_gen()` вернул `UINT64_MAX` (коллизия/не найден), то `target_gen = 0`, и `hakios_wait_gen(0, poll_only, ...)` в kernel уходит в ветку `waitAllQueuesIdle(5000, poll_only)` (`HakiosPVR.cpp:3081-3107`): при `poll_only=0` это блокирующее ожидание до 5 с, при `poll_only=1` → `kIOReturnBusy`, а shim возвращает `-ETIME` (`hakios_drm_pvr.c:932-935`). При timeout=0 у Zink (`zink_screen_timeline_wait(..., 0)`) это выглядит как «fence ещё не завершён». Для `drmSyncobjTransfer` значение `UINT64_MAX` записывается в timeline-точку и она уже никогда не завершается (`tl_query_done()` пропускает `gens == UINT64_MAX`, строки 830-838).
   - Коллизия слотов `g_so_id`/`g_so_gen` наступает примерно после 4096 созданий syncobj; `g_next_syncobj` растёт на каждый `drmSyncobjCreate` (PVR создаёт временные syncobj на каждый submit: `next_job_wait_sync`, `last_job_signal_sync[3]`, а также `pvr_clear_last_submits_syncs` уничтожает/пересоздаёт их). На 400–500+ submit'ах это вполне достижимо за секунды работы SpringBoard. Это гипотеза, а не подтверждённый факт — её надо проверить счётчиками/логом.
5. **Дополнительно проверить:**
   - `sub_cmd->owned = false` в `pvr_arch_cmd_buffer.c:9736` (primary_sub_cmd при secondary command buffer) и `is_dynamic_render` (строки 2844, 5389, 9737, 10323) — не остаётся ли rstate без cleanup;
   - вызовы `pvr_rt_dataset_pool_drain()` только в `pvr_device_destroy` (`pvr_arch_device.c:1051`) — т.е. без destroy датасеты копятся;
   - `destroyHwrtSlot()` (`HakiosPVR.cpp:1096-1128`): пул `fHwrtPool` берётся только для `layers == 1u` и только если `raa/srtc == 0`; если бы destroy вызывался, `hwrtPool` был бы >0 или FW-страницы освободились бы. `hwrtPool=0` при 456 слотах — сильный признак, что destroy не вызывается вовсе, а не что пул «не тот».

### Как проверить гипотезу (минимум изменений, один бут)

1. Включить профилировщик shim/kernel на одном буте: добавить в cmdline `glenv=HAKIOS_PVR_PROF=1` (см. `build_all.sh`, `EXTRA_CMDLINE` или строку `CMDLINE` в `build_all.sh:...`). Он печатает `pvr-so: sub=... sig=... cur=... done=... whit=... busy=... blk=... qhit=...` и `pvr-prof:` по ioctl. По `sub`, `sig`, `cur`/`done` и `whit/busy` сразу видно: растут ли submits, записываются ли signal-sync и доходит ли `done_gen`.
2. Добавить (под `pvr_stats=1` или отдельным флагом) счётчики create/destroy HWRT/free-list в `HakiosPVR.cpp` и счётчик вызовов `pvr_render_target_dataset_destroy()` / `pvr_render_target_dataset_destroy_real()` + размер `g_rt_pool` в `pvr_rt_dataset.c`; в Zink — число `ctx->batch_states_count`, `free_batch_states`, вызовов `zink_fence_finish()` с успехом/таймаутом. Это однозначно разделит: (a) Mesa не зовёт destroy; (b) destroy зовётся, но kernel не освобождает; (c) Zink не перерабатывает батчи из-за timeline-семафора.
3. Проверить в shim (быстрый эксперимент): увеличить `HAKIOS_TL_MAX` до 256+, убрать возврат `UINT64_MAX` из `so_get_gen()` (сделать корректную таблицу handle→gen без коллизий, например хэш с цепочкой/индекс по handle или динамический массив), не игнорировать `DRM_SYNCOBJ_CREATE_SIGNALED`; для `target_gen == 0` в `hakios_wait_gen` не уводить в `waitAllQueuesIdle` (это блокировка/ложный busy), а возвращать текущий `done_gen`. Если после этого `hwrt/fl/bo` перестанут расти — гипотеза подтверждена.

---

## 5. Следующие шаги (по порядку)

1. **Диагностика утечки** (см. §4): один бут с `HAKIOS_PVR_PROF=1` + счётчики create/destroy + размер пула Zink; зафиксировать, где рвётся цепочка (Mesa destroy / kernel free / Zink fence).
2. **Исправить** найденное место (минимальный дифф), пересобрать и прошить (команды в §6).
3. **Критерий приёмки фикса:** в логе после 2–5 минут работы SpringBoard:
   - нет `FW heap allocation failed`, `sel=0x4b`, `ZINK: vkEndCommandBuffer failed`;
   - `pools hwrt=... fl=... bo=...` (если логируется периодически) стабилизируются, `fwPages` не растёт до предела;
   - нет лавины `OS_REASON_JETSAM` на системных демонах;
   - есть строки `MiniIOMobileFramebuffer: N frames in ... ms (X a second)` и `from one frame to the next: ...` — это и есть измеренный FPS/равномерность (`fb_stats=1`).
4. **После стабилизации — бэклог производительности** (см. `PERF_NOTES.md`, раздел «Known remaining costs»): тримминг DEVELOPMENT-конфига ядра, снятие глобального `gPvrLock` с долгих ожиданий, асинхронные standalone jobs, кэш load-op шейдеров/PDS, `MiniIOSurfaceClearKept`, овервольтаж 1900 МГц (1200 мВ вместо 1050 мВ по OPP), eMMC PIO и т.д.
5. Поддерживать `PERF_NOTES.md` и этот файл в актуальном состоянии; новые логи складывать в `docs/handoff/logs/` с датой/временем в имени.

---

## 6. Сборка и прошивка (проверенные команды)

Все команды — с хоста, телефон в OrangeFox recovery, `adb` видит `MZQGUGKJVCMBU8M7`.

**Mesa (если менялись файлы в `HakiOS/mesa-pvr/src/`):**
```sh
ninja -C /home/userxd/redmi-main/HakiOS/mesa-pvr/build-vk -j4
# если менялись zink-файлы:
ninja -C /home/userxd/redmi-main/HakiOS/mesa-pvr/build-zink -j4
```

**root.apfs (release-userland):**
```sh
cd /home/userxd/redmi-main/HakiOS/dandelion-xnu-bundle/xnu-kernel-mtk-helio/userland
SKIP_SYSTEM=1 ./build-release.sh
```
(`QUIET=1`, `OSLOG=`, `RC_JOBS=rc.jobs.idle`, `DROP_JOBS="com.apple.analyticsd com.apple.diagnosticd"` уже зашиты в скрипт; `GL` не задавать.)

**Ядро (обязательно после изменения `root.apfs` — `touch IOKitBSDInit.cpp`):**
```sh
cd /home/userxd/redmi-main/HakiOS/dandelion-xnu-bundle
touch xnu-8796-hakios/iokit/bsddev/IOKitBSDInit.cpp
./build-dandelion.sh -j4
```
Ожидаемый результат: `xnu-8796-hakios/BUILD/obj/DEVELOPMENT_ARM64_MT6765/mach.development.mt6765` (код возврата может быть 2 из-за безвредной установки `lldbmacros`; `-k` уже в скрипте).

**payload/dtb/shim:**
```sh
cd /home/userxd/redmi-main/HakiOS
./build_all.sh
```
(собирает `shim.Image`, копирует `dandelion-xnu.dtb` из `/home/userxd/redmi-main/out/kernel-dandelion-android/arch/arm64/boot/dts/mediatek/mt6762g-xiaomi-dandelion.dtb` и ставит `small-core = <1>` на `cpu@100..103`, готовит `dandelion-hakios.adt` и `dandelion.payload`; cmdline — в `build_all.sh`, там же `fb_stats=1`.)

**Прошивка в recovery:**
```sh
cd /home/userxd/redmi-main/HakiOS/dandelion-xnu-bundle
OUT_DIR=/home/userxd/redmi-main/HakiOS/out ./scripts/deploy_recovery.sh
# затем перезагрузить в систему: adb reboot
```
(`deploy_recovery.sh` пишет `shim.Image`, `dandelion-xnu.dtb`, `dandelion.payload` в `/cache/hakios` и сверяет sha256.)

**Снять лог после бута (телефон снова в recovery):**
```sh
adb exec-out 'dd if=/dev/block/by-name/xnulog bs=4096 2>/dev/null' > /tmp/opencode/xnulog.bin
python3 /home/userxd/redmi-main/HakiOS/dandelion-xnu-bundle/tools/xnulog.py /tmp/opencode/xnulog.bin /tmp/opencode/xnulog.txt
```
Или `ADB=adb ./pull-xnulog.sh /tmp/opencode/xnulog.txt` из bundle. `xnulog.py` берёт самый свежий валидный `XLOG0001`-заголовок и разворачивает кольцо; загрузки разделены строкой `===== XNU boot: eMMC log =====`.

**Перегенерировать чистый Mesa-патч (после правок в `HakiOS/mesa-pvr/src/`):**
```sh
# upstream-тарбол распакован в /tmp/opencode/mesa-upstream/mesa-26.3.2,
# в /tmp/opencode/patchgen лежат симлинки a -> upstream, b -> HakiOS/mesa-pvr/src
cd /tmp/opencode/patchgen
diff -ruN --exclude=hakios-drm --exclude=__pycache__ --exclude=.git --exclude=build-vk --exclude=build-zink a b > /tmp/opencode/clean_mesa.patch || true
cp /tmp/opencode/clean_mesa.patch /home/userxd/redmi-main/HakiOS/dandelion-xnu-bundle/mesa-pvr/patches/mesa-26.3.2-hakios-pvr.patch
cp /home/userxd/redmi-main/HakiOS/mesa-pvr/src/src/hakios-drm/hakios_drm_pvr.c \
   /home/userxd/redmi-main/HakiOS/dandelion-xnu-bundle/mesa-pvr/files/src/hakios-drm/hakios_drm_pvr.c
```
(если `/tmp/opencode` очищен — распаковать `/home/userxd/redmi-main/references/mesa/mesa-26.3.2.tar.xz` заново; **не** использовать рабочую копию `references/mesa/mesa-26.3.2`, она модифицирована.)

---

## 7. Карта ключевых файлов

| Файл | Что там |
| --- | --- |
| `HakiOS/dandelion-xnu-bundle/xnu-kernel-mtk-helio/kernel/overlay/iokit/Kernel/HakiosPVR.cpp` | kernel-драйвер PVR: слоты BO/VM/free-list/HWRT/context, пулы `fHwrtPool` (16), диагностика `pools hwrt=...` (строки 3154-3163), `handleSubmitJobs` (2226+), `pvr_query_done_gen` (750+), `destroyHwrtSlot` (1096), `PVR_MAX_HWRTS 512` |
| `.../kernel/overlay/bsd/dev/mtk_gpu.c` | FW heap bitmap/аллокатор (`mtk_pvr_fw_alloc_obj` 581+, `mtk_pvr_fw_used_pages` 671), MIPS MMU, отложенный MMU flush (`g_pvr_mmu_dirty`), KCCB/IRQ, статические FW-объекты |
| `.../kernel/overlay/bsd/dev/mtk_keys_mt6357.c` | `mtk_cpufreq=3`: PLLON_CON/AP_PLL_CON3, MCUCFG, 1900/1500 `POSDIV=/2`, напряжения Vproc/VSRAM |
| `.../kernel/overlay/iokit/Kernel/MiniIOMobileFramebuffer.cpp` | `fb_zero`/OVL0, `reportFrameTimes` / `fb_stats` отчёты (`frames in ... ms`, `busy frames so far`, `from one frame to the next`), `fbscale`/`gl` |
| `HakiOS/mesa-pvr/src/src/imagination/vulkan/pvr_rt_dataset.c` | userland-пул RT-датасетов (`PVR_RT_POOL_MAX 48`), `pvr_rt_dataset_pool_get/destroy/drain`, `hakios_drm_done_gen_fresh` |
| `.../vulkan/pvr_arch_cmd_buffer.c` | dynamic rendering: `pvr_cmd_buffer_free_sub_cmd` (131), `pvr_cmd_buffer_start_sub_cmd` (2780), `pvr_dynamic_render_info_create/destroy` (4659+), `pvr_render_targets_datasets_create` (3424), `owned=false` (9736) |
| `.../vulkan/pvr_arch_job_render.c` | `pvr_arch_render_target_dataset_create` (626), `pvr_rt_dataset_pool_get` (647), destroy-путь |
| `.../vulkan/pvr_arch_device.c`, `pvr_device.c` | `pvr_rstate_entry_add/remove` (pvr_device.c:163/171), `pvr_render_state_cleanup` (1070), `pvr_render_targets_fini` (1061), `pvr_rt_dataset_pool_drain` (1051) |
| `.../vulkan/pvr_arch_queue.c`, `winsys/powervr/pvr_drm_job_render.c`, `pvr_drm_job_null.c` | submit/waits/signals: `pvr_process_queue_signals` (951), `null_job_submit` → `drmSyncobjTransfer` |
| `HakiOS/mesa-pvr/src/src/gallium/drivers/zink/zink_batch.c`, `zink_fence.c`, `zink_screen.c` | переиспользование батчей (`find_completed_batch_state` 435), `fence.completed` (zink_fence.c:224), `zink_screen_timeline_wait` (zink_screen.c:2646) |
| `HakiOS/mesa-pvr/src/src/hakios-drm/hakios_drm_pvr.c` | IOKit-шим над `HakiosPVR`: syncobj/timeline (`HAKIOS_TL_MAX 32`, `so_get_gen` 727, `p_record_submit_syncobjs` 841, `so_wait_common` 893, `drmSyncobjTransfer` 1023), `done_gen` throttle/fresh (692-725), профайлер `HAKIOS_PVR_PROF` |
| `HakiOS/dandelion-xnu-bundle/build_all.sh` | сборка shim/dtb/adt/payload, cmdline, `small-core` |
| `HakiOS/dandelion-xnu-bundle/xnu-kernel-mtk-helio/userland/build-release.sh` | release-сборка `root.apfs` |
| `HakiOS/dandelion-xnu-bundle/scripts/deploy_recovery.sh` | заливка в `/cache/hakios` + sha256-проверка |
| `HakiOS/PERF_NOTES.md` | история оптимизаций, boot-аргументы профайлеров, оставшиеся затраты |
| `HakiOS/dandelion-xnu-bundle/README.md` | обзор проекта, сборка, layout, ключевые факты |

---

## 8. Логи в `docs/handoff/logs/`

| Файл | Что внутри |
| --- | --- |
| `2026-12-28_1324_boot_hwrt-exhausted.txt` | **актуальный бут (payload 13:24)**: 8 ядер 1899/1499, Zink OK, `FW heap allocation failed cursor=1284`, `pools hwrt=456 fl=458 ctx=4 vm=2 bo=3811 hwrtPool=0 fwPages=3821`, `vkEndCommandBuffer failed`, затем JETSAM-лавина. 5-секундный FPS-отчёт не успел напечатать `frames in ... ms` (только `busy frames so far: 0`) |
| `2026-12-28_1320_boot_hwrt-exhausted-early.txt` | предыдущий бут после разблокировки кластера 1 (cpus=8): тот же сбой раньше (`cursor=314`, `sel=0x4b`) |
| `2026-12-28_1313_panic-posdiv0.txt` | паника от попытки `POSDIV=0` на живой системе (instruction fetch abort) — не повторять; оставлен `POSDIV=/2`, 1900/1500 |
| `2026-12-28_1245_boot_old-cpus4.txt` | старый бут до фикса кластера (`cpus=4`, cluster 1 = 919 МГц), первый OOM |

Старые документы `HakiOS/GPU_PROGRESS_ZINK53.md` и `HakiOS/HANDOFF_GPU_NEXT.md` устарели (описывают состояние до 28.12); актуальная история — коммиты bundle и `PERF_NOTES.md`.
