<div align="center">

# 🟣 Sober Executor — اجراکننده‌ی Lua برای Sober (روبلوکس روی لینوکس)
**کل تجربه‌ی روبلوکس روی لینوکس: Sober + اکسترنال Lua Executor + منوی اختصاصی Noa — از صفر تا صد با یک اسکریپت.**

[![English](https://img.shields.io/badge/Language-English-purple?style=for-the-badge)](README.md)
[![Persian](https://img.shields.io/badge/Language-Persian-green?style=for-the-badge)](README_fa.md)

<img src="https://img.shields.io/badge/Platform-Linux-4B0082?style=for-the-badge&logo=linux&logoColor=white" />
<img src="https://img.shields.io/badge/Architecture-x86__64-6A0DAD?style=for-the-badge" />
<img src="https://img.shields.io/badge/Engine-Lua-7C3AED?style=for-the-badge" />
<img src="https://img.shields.io/badge/Made%20by-Noa-57027D?style=for-the-badge" />
</div>

---

> [!WARNING]
> 🛑 **ویندوزی‌ها:** این پروژه فقط **لینوکس x86_64** هست و دور **Sober** (اجرای کلاینت اندرویدی روبلوکس روی لینوکس از طریق Flatpak) ساخته شده. GPU با **Vulkan** (Intel/AMD/NVIDIA) و حدود ۲ گیگ فضای خالی لازمه.

---

## 🔥 چیه؟

**Noa Cheat** یه سیستم‌عامل‌بازی کامل برای روبلوکس روی لینوکسه:

- **Sober** رو نصب می‌کنه، اون هم داخل یه سندباکس کامل (پوشه‌ی `home/` خود پروژه) — نه `~/.config` واقعی‌ات دست می‌خوره نه `~/.local` نه `~/.var`.
- یه **Lua Executor خارجی** می‌سازه و داخل کلاینت تزریق می‌کنه (`exec_hook.so` با `/etc/ld.so.preload` داخل سندباکس Flatpak). اسکریپت‌ها روی VM خود روبلوکس با globals واقعی اجرا می‌شن.
- **منوی Noa** — فورک تم‌شده‌ی [Infinite Yield](https://github.com/EdgeIY/infiniteyield) با تم **Obsidian + بنفش سلطنتی (`#57027D`)**، تمام برندینگ «Noa Cheat»، حالت دسکتاپ و بدون دکمه‌ی شناور موبایل.
- **جوین خودکار بازی‌های ذخیره‌شده** + **لود خودکار اسکریپت‌ها برای هر بازی**.
- **قفل پرفورمنس و تنظیمات** (governor روی performance، بستن برنامه‌های سنگین، FPS بدون محدودیت، گرافیک پایین، فول‌اسکرین، CameraToggle، سنسیویتی، صدا) در هر اجرا.
- **آفست‌ها رو خودش پیدا می‌کنه** (AOB signature scan روی کلاینت نصب‌شده) — بعد از آپدیت روبلوکس فقط `./install.sh` رو دوباره بزن.

---

## ✨ امکانات

### 🧠 Lua Executor
- اجرای کامل اسکریپت‌های Lua روی VM واقعی روبلوکس
- کامپایلر Lua روی هاست + **remap اوپ‌کدها** (`op * 227 & 0xff`) مطابق جدول کلاینت
- **بای‌پس capability gate** به‌صورت گذرا (بدون patch دائمی متن) برای دسترسی به `Players`, `Workspace`, `UserSettings`, `Instance.new`, …
- APIها: `loadstring`, `HttpGet`, `getgenv`, `getrawmetatable`, `hookmetamethod`, `hookfunction`, `getscriptbytecode`, `getloadedmodules`, `getconnections`, `getnilinstances`, فایل، `lz4`, هش‌ها و …
- **منوی Noa**: حدود ۲۵۰ کامند Infinite Yield؛ با کلید **`;`** داخل بازی باز می‌شه

### 🎮 مدیریت بازی — `sober-play`
- ذخیره‌ی بازی فعلی (PlaceId + اسم واقعی از API + اسکریپت‌هایی که این سشن اجرا کردی)
- جوین مستقیم: `sober-play "Climb Scary Worm Tower 3"`
- Autoload هر بازی: `sober-play add <بازی> <اسکریپت>` / `del`
- بعد از جوین، **Noa** + اسکریپت‌های اضافه‌ی همون بازی خودکار لود می‌شن

### ⚡ حالت پرفورمنس
- بستن Firefox/Chromium/Telegram/Discord/Spotify/Steam/VLC/OBS/…
- governor همه‌ی هسته‌ها روی `performance` (در صورت دسترسی sudo)
- `renice -10` روی Sober/Main
- FFlagها: `DFIntTaskSchedulerTargetFps=9999`, `FFlagDebugGraphicsPreferVulkan=true`
- تنظیمات روبلوکس هم توی XML و هم زنده بعد از جوین اعمال می‌شن:
  سنسیویتی `0.25`، دوربین `CameraToggle`، گرافیک `Performance / Level01`، `FramerateCap=-1`، فول‌اسکرین `true`، صدا `0.5`

---

## 🚀 نصب (از صفر تا صد)

```bash
git clone https://github.com/User-Noa/Sober-Executor.git
cd Noa-Cheat
chmod +x install.sh
./install.sh
```

اسکریپت نصب خودش:

1. پیش‌نیازها رو با پکیج‌منیجر نصب می‌کنه (`pacman` / `apt` / `dnf` / `zypper`)
2. سندباکس ایزوله رو می‌سازه
3. **Sober** + اکستنشن گرافیکی `org.freedesktop.Platform.GL.default//26.08` رو نصب می‌کنه
4. **Lua** رو کلون و بیلد می‌کنه (`luau_compile` + `shim.luac`)
5. یه بار Sober رو باز می‌کنه تا روبلوکس رو دانلود کنه — **تو لاگین می‌کنی** (فقط یک‌بار؛ کوکی‌ها داخل سندباکس می‌مونن)
6. از APK نصب‌شده `libroblox.so` رو درمیاره و با **AOB signature** همه‌ی آفست‌ها رو پیدا می‌کنه
7. `exec_hook.so` رو می‌سازه، سیمبول‌چک می‌کنه، پروفایل و shim رو کپی می‌کنه و تنظیمات رو اعمال می‌کنه

> توی مرحله‌ی ۵ داخل پنجره‌ی Sober لاگین کن، صبر کن صفحه‌ی Home بیاد، بعد توی ترمینال **ENTER** بزن.

---

## 🕹️ استفاده

```bash
./bin/sober-play                         # باز کردن عادی Sober (Home)
./bin/sober-play "Climb Scary Worm Tower 3"   # جوین مستقیم بازی ذخیره‌شده + Noa خودکار
./bin/sober-play list                    # لیست بازی‌های ذخیره‌شده
./bin/sober-play save [اسم]              # ذخیره‌ی بازی فعلی + اسکریپت‌های سشن
./bin/sober-play add "بازی" Esp          # اضافه کردن اسکریپت به autoload اون بازی
./bin/sober-play del "بازی" Esp
./bin/sober-play rm "بازی"
./bin/sober-play stop                    # بستن کلاینت
./bin/sober-play clean                   # پاکسازی کش‌ها/کرش‌دامپ‌ها/تمپ‌ها
./bin/sober-play --help                  # راهنمای کامل با مثال
```

اجرای Lua:

```bash
./bin/sx Noa                       # لود منوی Noa از scripts/Noa.lua
./bin/sx MyScript                  # هر اسکریپت داخل scripts/ (بدون نیاز به .lua)
./bin/sx -c 'print(game.PlaceId)'  # کد مستقیم
```

خروجی `print` توی `logs/sober-inject.log` و `home/.var/app/org.vinegarhq.Sober/scratch/exec_console.log` ثبت می‌شه.

---

## 🔄 بعد از آپدیت روبلوکس

```bash
# یه بار Sober رو باز کن تا APK جدید رو دانلود کنه، بعد:
./install.sh
```
دوباره آفست‌ها رو از امضاها پیدا می‌کنه و hook رو می‌سازه. اگه امضایی نخورد: `python3 src/aob/aob_dump.py --scan <name>`.

---

## 🧯 عیب‌یابی

| مشکل | راه‌حل |
|---|---|
| `SDL_CreateWindow failed: Could not get EGL display` / کرش موقع جوین | اکستنشن GL نصب نیست: `./bin/sbx flatpak install --user -y flathub org.freedesktop.Platform.GL.default//26.08` (برای NVIDIA نسخه‌ی `GL.nvidia-*` مناسب رو نصب کن) |
| `hook offline on 127.0.0.1:6767` | Sober با `sober-play`/`sober-inject` باز نشده یا هنوز داخل بازی نیستی |
| `PROFILE missing` | روبلوکس آپدیت شده → `./install.sh` |
| `hook did not come up` | سندباکس قدیمی مونده: `sober-play stop`، ۲ ثانیه صبر، دوباره |
| منوی `;` نمیاد | بعد از جوین `./bin/sx Noa` رو بزن (یا با `sober-play "<بازی>"` باز کن) |

---

## ⚠️ نکات و کردیت

- این پروژه برای **یادگیری و تحقیق** روی game-modding و reverse engineering لینوکسه. استفاده از چیت ممکنه به بن‌شدن اکانت روبلوکست منجر بشه — مسئولیتش با خودته.
- **Sober** © [VinegarHQ](https://sober.vinegarhq.org) — از Flathub نصب می‌شه و توی این ریپو نیست.
- **Infinite Yield** © [EdgeIY](https://github.com/EdgeIY/infiniteyield) — پایه‌ی منوی **Noa**.
- **Lua** © [luau-lang](https://github.com/luau-lang/luau).
- معماری hook/shim بر اساس تحقیقات عمومی reverse engineering سوبر (`jenshinaebal-creator/sober`) هست که برای جوین پایدار اصلاح و تکمیل شده.

