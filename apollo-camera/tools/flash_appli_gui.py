#!/usr/bin/env python3
"""Apollo烧录工具 — STM32N6 NOR(XSPI2) FSBL + Appli 一键签名/烧录 GUI, 跨平台, 仅用标准库 tkinter.

两条流水线 (均从 ELF 出发, 对应官方 postbuild.sh):
  FSBL : elf --objcopy--> bin --SigningTool(-nk -of 0x80000000 -t fsbl -hv 2.3 -align)--> 签名bin --写--> NOR 0x70000000
  Appli: elf --objcopy--> bin --SigningTool(-nk -hv 2.3 -align)--> 签名bin --写--> NOR 0x70100000
  烧录顺序固定 先 Appli 后 FSBL (中途断电也不会让板子没有第一阶段引导).

启动链 (烧完后断电重上电):
  BootROM(读XSPI2固定映射0x70000000的STM2头) --拷进SRAM2--> FSBL --MapMemory+跳0x70100400--> Appli(NOR原地XIP)

值来源: scripts/.env (见 .env.example); 没有 .env 时字段留空, 灰色提示引导选择.
运行: cd scripts && uv run python flash_appli_gui.py  (或 .venv/bin/python flash_appli_gui.py)
"""
import os
import queue
import re
import struct
import subprocess
import sys
import threading
import time
from pathlib import Path

import tkinter as tk
from tkinter import filedialog, messagebox, ttk
from tkinter import font as tkfont

PROJECT_ROOT = Path(__file__).resolve().parent.parent
ENV_FILE = Path(__file__).resolve().parent / ".env"
# 东南大学原配色校徽, 来自 github.com/seumxc/SEU-Logo (官方VI描摹版), 已缩至256px
LOGO_FILE = Path(__file__).resolve().parent / "assets" / "seu_logo.png"
DEFAULT_LOADER_NAME = "STM32N6_MT25QU02_4S4S4S.stldr"
SECTOR_SIZE = 0x1000  # 自建加载器声明 65536 个 4KB 扇区 (实测, 不是 64KB)
FSBL_RESERVED = 0x10000  # NOR 头部 64KB 留给 FSBL, Appli 擦除不得触碰
IS_WIN = sys.platform.startswith("win")
UNLOCK = "\x00__unlock__"  # 内部哨兵, 不是给用户看的日志
ANSI_OTHER_RE = re.compile(r"\x1b\][^\x07]*\x07|\x1b\[[0-9;]*[^0-9A-Za-z;]")  # OSC/乱控码: 直接去掉

# ST 工具输出带 ANSI 颜色码(管道模式下也发), 解析成 Text 标签而不是丢掉
SGR_RE = re.compile(r"\x1b\[([0-9;]*)m")
ANSI_FG = {0: "#000000", 1: "#c0392b", 2: "#27ae60", 3: "#b7950b", 4: "#2471a3",
           5: "#8e44ad", 6: "#148f9f", 7: "#7f8c8d"}
ANSI_FG_B = {0: "#555555", 1: "#e74c3c", 2: "#2ecc71", 3: "#f1c40f", 4: "#5499c7",
             5: "#a569bd", 6: "#45c9d9", 7: "#ecf0f1"}
TS_COLOR = "#9aa0a6"  # 日志时间戳灰色

# env 名 -> cfg 键 (允许多个 env 名映射到同一 cfg 键, 做向后兼容)
ENV_KEYS = {"FSBL_ELF": "fsbl_elf", "FSBL_OFFSET": "fsbl_offset",
            "APPLI_ELF": "appli_elf", "APPLI_OFFSET": "appli_offset",
            "ELF": "appli_elf", "OFFSET": "appli_offset",  # 旧键兼容
            "CUBE_BIN": "cube_bin", "OBJCOPY": "objcopy", "LOADER": "loader",
            "MAP_BASE": "map_base", "PORT": "port"}
DEFAULTS = {"fsbl_offset": "0x70000000", "appli_offset": "0x70100000",
            "map_base": "0x70000000", "port": "SWD"}
PLACEHOLDERS = {
    "fsbl_elf": "勾选后必选: FSBL 的 .elf (用 AXISRAM2_fsbl.ld 构建, Reset≈0x3418xxxx)",
    "appli_elf": "勾选后必选: Appli 的 .elf (用 ROMxspi2.ld 构建, Reset≈0x70100401)",
    "fsbl_offset": "FSBL 烧录地址, 默认 0x70000000 (NOR 偏移 0)",
    "appli_offset": "Appli 烧录地址, 默认 0x70100000 (NOR 偏移 0x100000)",
    "cube_bin": "必选: STM32CubeProgrammer 的 bin 目录 (含 STM32_Programmer_CLI)",
    "objcopy": "必选: arm-none-eabi-objcopy 可执行文件 (CubeIDE 工具链内)",
    "loader": "烧录必选: 外部存储器加载器 .stldr (选CubeProgrammer目录后自动带出)",
    "map_base": "烧录必选: XSPI2 映射基址, 例如 0x70000000",
    "port": "必选: SWD / JTAG / usb1",
}

# 镜像槽规格: order 决定烧录先后(小者先烧); sign 是签名工具的额外参数; expect 是 Reset 应落区间
SLOT_SPEC = {
    "fsbl":  dict(label="FSBL",  order=1, expect="ram",
                  sign=["-t", "fsbl", "-of", "0x80000000"]),
    "appli": dict(label="Appli", order=0, expect="nor", sign=[]),
}

VECTOR_CJK = ("Noto Sans CJK SC", "Noto Sans CJK TC", "Noto Sans CJK JP",
              "WenQuanYi Micro Hei", "WenQuanYi Zen Hei", "Source Han Sans SC",
              "Droid Sans Fallback")
CJK_MONO = ("Noto Sans Mono CJK SC", "Noto Sans Mono CJK TC")

_XFT_PROBE = (
    "import tkinter as tk;from tkinter import font as tkfont;"
    "r=tk.Tk();r.withdraw();"
    "fams=set(tkfont.families(r));"
    "print(any(f in fams for f in %r));"
    "r.destroy()" % (VECTOR_CJK,)
)


def reexec_with_xft_python():
    """Tk 未编译 Xft(Anaconda 的 Python 常见)时只能拿 X11 位图字体, 中文放大后发虚.
    若系统 Python 的 Tk 能看到向量中文字体, 就换它重启本脚本."""
    if os.environ.get("APOLLO_GUI_XFT") or not sys.platform.startswith("linux"):
        return
    for py in ("/usr/bin/python3", "/usr/bin/python3.12",
               "/usr/bin/python3.11", "/usr/bin/python3.10"):
        if not os.access(py, os.X_OK):
            continue
        if os.path.realpath(py) == os.path.realpath(sys.executable):
            continue
        try:
            r = subprocess.run([py, "-c", _XFT_PROBE],
                               capture_output=True, text=True, timeout=15)
        except Exception:
            continue
        if r.returncode == 0 and r.stdout.strip() == "True":
            script = os.path.abspath(sys.argv[0])
            if not os.path.isfile(script):
                return
            os.environ["APOLLO_GUI_XFT"] = "1"
            os.execv(py, [py, script, *sys.argv[1:]])


def configure_cjk_fonts(root):
    """把 Tk 默认字体落到向量中文字体, 避免中文变豆腐块或位图字体发虚.

    Tk 不做字体回退: 默认字体缺 CJK 字形时界面中文会成方块; 只有 X11 核心位图字体时
    放大后又模糊. 这里优先选 Noto/文泉驿等向量字体, 并把大小抬到至少 11pt.
    """
    fams = set(tkfont.families(root))
    if not any(f in fams for f in VECTOR_CJK):
        root.withdraw()
        reexec_with_xft_python()  # 成功则进程被替换, 不会返回
        root.deiconify()

    cjk = next((f for f in VECTOR_CJK if f in fams), None)
    if cjk is None:
        hints = ("noto sans cjk", "wenquanyi", "source han", "droid sans fallback",
                 "yahei", "pingfang", "heiti", "gothic")
        cjk = next((f for f in sorted(fams) if any(h in f.lower() for h in hints)), None)
    if cjk is None:
        return

    try:
        base = tkfont.nametofont("TkDefaultFont").actual("size")
    except tk.TclError:
        base = 11
    size = max(base, 11)

    for name in ("TkDefaultFont", "TkTextFont", "TkMenuFont", "TkTooltipFont",
                 "TkIconFont", "TkHeadingFont", "TkCaptionFont",
                 "TkSmallCaptionFont"):
        try:
            tkfont.nametofont(name).configure(family=cjk)
        except tk.TclError:
            pass
    mono = next((f for f in CJK_MONO if f in fams), cjk)
    for name in ("TkDefaultFont", "TkTextFont", "TkMenuFont", "TkTooltipFont"):
        try:
            tkfont.nametofont(name).configure(size=size)
        except tk.TclError:
            pass
    try:
        tkfont.nametofont("TkFixedFont").configure(family=mono, size=size)
    except tk.TclError:
        pass
    root.option_add("*Font", "{%s} %d" % (cjk, size))


def exe(name):
    return name + ".exe" if IS_WIN else name


def load_env():
    """极简 .env 解析: KEY=VALUE, 支持 # 注释与引号, 未识别的键忽略; 空值用 DEFAULTS 兜底."""
    vals = {k: "" for k in ENV_KEYS.values()}
    try:
        text = ENV_FILE.read_text(encoding="utf-8")
    except OSError:
        text = ""
    for line in text.splitlines():
        line = line.strip()
        if not line or line.startswith("#") or "=" not in line:
            continue
        k, v = line.split("=", 1)
        key = ENV_KEYS.get(k.strip().upper())
        if key:
            vals[key] = v.strip().strip('"').strip("'")
    for k, d in DEFAULTS.items():
        if not vals.get(k):
            vals[k] = d
    return vals


# ---------------------------------------------------------------- 流水线 --
class Pipeline:
    def __init__(self, cfg, log):
        self.cfg = cfg
        self.log = log
        self.cube = Path(cfg["cube_bin"]) if cfg.get("cube_bin") else None
        self.cli = self.cube / exe("STM32_Programmer_CLI") if self.cube else None
        self.sign_tool = self.cube / exe("STM32_SigningTool_CLI") if self.cube else None

    def _stream(self, argv):
        """运行命令, 逐行喂给 log, 返回 exit code (不抛异常)."""
        self.log("$ " + " ".join(f'"{a}"' if " " in str(a) else str(a) for a in argv))
        kwargs = {}
        if IS_WIN:
            kwargs["creationflags"] = 0x08000000  # CREATE_NO_WINDOW
        p = subprocess.Popen([str(a) for a in argv], stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT, text=True, bufsize=1,
                             encoding="utf-8", errors="replace", **kwargs)
        for line in p.stdout:
            line = ANSI_OTHER_RE.sub("", line).rstrip()
            if line:
                self.log(line)
        return p.wait()

    def _run(self, argv):
        rc = self._stream(argv)
        if rc != 0:
            raise RuntimeError(f"命令失败 (exit {rc}): {Path(str(argv[0])).name}")
        return rc

    # ---- 测试连接 ----
    def test_connection(self):
        port = self.cfg.get("port") or "SWD"
        self.log(f"=== 测试连接 MCU (port={port}) ===")
        rc = self._stream([self.cli, "-c", f"port={port}"])
        if rc == 0:
            self.log("✅ 已连接到 MCU (设备识别成功, 可以烧录)")
        else:
            self.log(f"❌ 连接失败 (exit {rc}). 排查: ST-Link 接好? BOOT 模式拨对? "
                     f"port 选对(SWD/usb1)? 是否被 CubeIDE/CubeProgrammer 占用?")

    # ---- 单个镜像: objcopy + 护栏 + 签名 ----
    def prepare(self, kind, do_flash):
        spec = SLOT_SPEC[kind]
        elf = Path(self.cfg[f"{kind}_elf"])
        objcopy = self.cfg["objcopy"]
        if not elf.is_file():
            raise RuntimeError(f"{spec['label']}: 请选择有效的 .elf 文件 ({elf})")
        if not objcopy:
            raise RuntimeError("objcopy 未设置 (编辑 .env 或界面浏览选择)")
        binf = elf.parent / f"{kind}.bin"
        signed = elf.parent / f"{kind}_sign.bin"

        self.log(f"──────── {spec['label']} 准备 ────────")
        self._run([objcopy, "-O", "binary", elf, binf])
        raw = binf.stat().st_size
        self.log(f"bin: {binf}  ({raw} 字节)")
        sp, reset = struct.unpack("<2I", binf.open("rb").read(8))
        self.log(f"向量表: SP={sp:#010x}  Reset={reset:#010x}")
        self._guard(kind, reset, do_flash)

        signed.unlink(missing_ok=True)  # 签名工具输出只读, 重签前删除
        self._run([self.sign_tool, "-bin", binf, "-nk", "-hv", "2.3", "-align",
                   "-o", signed, "-s", *spec["sign"]])
        ssz = signed.stat().st_size
        self.log(f"signed: {signed}  ({ssz} 字节, header+padding=0x400)")
        if ssz - raw != 0x400:
            raise RuntimeError(f"{spec['label']} 签名头差值 {ssz - raw} != 0x400 "
                               "(防双重 padding / 头版本不符)")
        return dict(kind=kind, signed=signed, size=ssz,
                    offset=int(self.cfg[f"{kind}_offset"], 16))

    # ---- 护栏: 按槽方向校验 Reset 向量 ----
    def _guard(self, kind, reset, do_flash):
        in_ram = 0x34000000 <= reset <= 0x35FFFFFF
        in_nor = 0x70000000 <= reset <= 0x70FFFFFF
        if kind == "fsbl":
            # FSBL 由 BootROM 拷进 SRAM2 运行, Reset 必须在内部 RAM
            if not in_ram:
                raise RuntimeError(
                    f"FSBL Reset={reset:#x} 不在内部 RAM(0x34xxxxxx). FSBL 须运行于 SRAM2 — "
                    "请确认用 AXISRAM2_fsbl.ld 链接")
            self.log("护栏: FSBL Reset 在 SRAM2 ✅ (符合 BootROM 拷进 RAM 运行)")
        else:
            # Appli 在 NOR 原地 XIP, Reset 必须落在映射区; 落在 RAM 说明用了 LRUN.ld
            if in_ram:
                if do_flash:
                    raise RuntimeError(
                        f"Appli Reset={reset:#x} 指向内部 RAM: 这是 LRUN.ld 链接的镜像, "
                        "XIP 启动必 HardFault. 请在 CubeIDE 换成 ROMxspi2.ld 重新构建 "
                        "(期望 Reset≈0x70100401) 再烧录")
                self.log(f"⚠ Appli Reset={reset:#x} 在 RAM(LRUN链接); 仅签名模式不拦截, 烧录会报错")
            elif in_nor:
                self.log("护栏: Appli Reset 在 NOR(0x70xxxxxx) ✅ (符合 XIP 原地执行)")
            else:
                self.log(f"⚠ Appli Reset={reset:#x} 既不在 NOR 也不在 RAM, 请人工确认链接脚本")

    # ---- 单个镜像: 擦 + 写 + 校验 ----
    def flash_one(self, item):
        kind = item["kind"]
        spec = SLOT_SPEC[kind]
        loader = Path(self.cfg["loader"])
        if not loader.is_file():
            raise RuntimeError(f"外部加载器不存在: {loader}")
        offset = item["offset"]
        base = int(self.cfg["map_base"], 16)
        if offset < base:
            raise RuntimeError(f"{spec['label']} 烧录偏移 {offset:#x} < 映射基址 {base:#x}, 请检查")
        argv = [self.cli, "-c", f"port={self.cfg['port']}", "-y", "-el", loader]
        if self.cfg["erase"]:
            s0 = (offset - base) // SECTOR_SIZE
            s1 = s0 + (item["size"] + SECTOR_SIZE - 1) // SECTOR_SIZE
            if kind == "appli" and s0 < FSBL_RESERVED // SECTOR_SIZE:
                raise RuntimeError("Appli 擦除范围触及 FSBL 区 (NOR 头部 64KB), 已阻止以免变砖")
            argv += ["-e", s0, s1 - 1]
            self.log(f"erase: sector {s0}..{s1 - 1} (NOR 片内 {s0 * SECTOR_SIZE:#x} 起 "
                     f"{(s1 - s0) * SECTOR_SIZE} 字节)")
        argv += ["-w", item["signed"], hex(offset), "-v"]
        self.log(f"──────── 烧录 {spec['label']} → {offset:#x} ────────")
        self._run(argv)
        if kind == "fsbl":
            self.log("FSBL 烧录+校验完成. attach 检查 $pc∈0x34xxxxxx (SRAM2)")
        else:
            self.log("Appli 烧录+校验完成. attach 检查 $pc∈0x701xxxxx, VTOR(0xE000ED08)=0x70100400")

    # ---- 总入口 ----
    def run(self, mode):
        if mode == "test":
            self.test_connection()
            return
        slots = [k for k in ("fsbl", "appli") if self.cfg.get(f"en_{k}")]
        if not slots:
            raise RuntimeError("没有勾选任何镜像槽 (FSBL / Appli 至少选一个)")
        do_flash = (mode == "flash")

        # 阶段一: 先把所有勾选镜像 objcopy+签名+护栏 (任一失败就不碰硬件)
        items = [self.prepare(k, do_flash)
                 for k in sorted(slots, key=lambda x: SLOT_SPEC[x]["order"])]
        if not do_flash:
            self.log("仅签名模式: 完成, 未触碰硬件")
            return

        # 阶段二: 按 order 烧录 (Appli 先, FSBL 后)
        for item in sorted(items, key=lambda i: SLOT_SPEC[i["kind"]]["order"]):
            self.flash_one(item)
        self.log("✅ 全部烧录+校验完成. 断电重上电看启动链: "
                 "BootROM → FSBL(SRAM2) → Appli(XIP@NOR 0x70100400)")


# ---------------------------------------------------------------- GUI --
class App:
    def __init__(self, root):
        self.root = root
        root.title("Apollo烧录工具")
        if LOGO_FILE.is_file():
            try:
                self._icon = tk.PhotoImage(file=str(LOGO_FILE))  # 必须持引用, 否则被GC图标消失
                root.iconphoto(True, self._icon)
            except tk.TclError:
                pass
        self.q = queue.Queue()
        self.busy = False
        self._hints = []
        self.slot_widgets = {"fsbl": [], "appli": []}  # 随启用勾选联动 disable 的控件
        vals = load_env()
        self.var = {k: tk.StringVar(value=vals[k]) for k in ENV_KEYS.values()}
        self.en = {"fsbl": tk.BooleanVar(value=True), "appli": tk.BooleanVar(value=True)}
        self.erase = tk.BooleanVar(value=not os.environ.get("NO_ERASE"))

        g = ttk.Frame(root, padding=10)
        g.pack(fill="both", expand=True)
        r = 0

        # ---- 两个镜像槽 ----
        r = self._slot_card(g, r, "fsbl")
        r = self._slot_card(g, r, "appli")

        # ---- 公共设置 ----
        common = ttk.LabelFrame(g, text="公共设置", padding=8)
        common.grid(row=r, column=0, sticky="ew", pady=4)
        g.columnconfigure(0, weight=1)
        r += 1
        cr = 0
        cr = self._file_row(common, cr, "CubeProgrammer bin", "cube_bin",
                            lambda: filedialog.askdirectory(), on_change=self._cube_changed)
        cr = self._file_row(common, cr, "objcopy", "objcopy", lambda: filedialog.askopenfilename(
            filetypes=[("objcopy", exe("arm-none-eabi-objcopy")), ("所有文件", "*.*")]))
        cr = self._file_row(common, cr, "加载器 .stldr", "loader", lambda: filedialog.askopenfilename(
            filetypes=[("stldr", "*.stldr"), ("所有文件", "*.*")]))
        cr = self._entry_row(common, cr, "映射基址(XSPI2)", "map_base")
        ttk.Label(common, text="连接口").grid(row=cr, column=0, sticky="w")
        self.port_cb = ttk.Combobox(common, textvariable=self.var["port"],
                                    values=("SWD", "JTAG", "usb1"), width=34)
        self.port_cb.grid(row=cr, column=1, sticky="w", pady=2)
        self._attach_placeholder(self.port_cb, "port")
        cr += 1
        ttk.Checkbutton(common, text="写之前擦除镜像覆盖的 sector (Appli 不会擦 0x0 的 FSBL 区)",
                        variable=self.erase).grid(row=cr, column=1, sticky="w")
        common.columnconfigure(1, weight=1)

        # ---- 按钮 ----
        bts = ttk.Frame(g)
        bts.grid(row=r, column=0, sticky="w", pady=8)
        r += 1
        self.b_test = ttk.Button(bts, text="测试连接 MCU", command=lambda: self._start("test"))
        self.b_sign = ttk.Button(bts, text="仅签名 (不碰硬件)", command=lambda: self._start("sign"))
        self.b_flash = ttk.Button(bts, text="一键烧录 (勾选的镜像)", command=lambda: self._start("flash"))
        self.b_test.pack(side="left")
        self.b_sign.pack(side="left", padx=8)
        self.b_flash.pack(side="left")

        # ---- 日志 ----
        self.txt = tk.Text(g, width=96, height=20, state="disabled")
        self.txt.grid(row=r, column=0, sticky="nsew")
        spec = self.txt.cget("font")
        try:
            base = tkfont.nametofont(spec)
        except tk.TclError:  # cget 可能是 "{family} size" 字体描述, 不是命名字体
            base = tkfont.Font(root=self.txt, font=spec)
        bold = base.copy(); bold.configure(weight="bold")
        for i in range(8):
            self.txt.tag_configure(f"ansi{i}", foreground=ANSI_FG[i])
            self.txt.tag_configure(f"ansi{i}b", foreground=ANSI_FG_B[i])  # 亮色变体, 与 ansi_b 叠加出粗体
        self.txt.tag_configure("ansi_b", font=bold)
        self.txt.tag_configure("ts", foreground=TS_COLOR)  # 时间戳灰色
        g.rowconfigure(r, weight=1)

        if not ENV_FILE.is_file():
            self.log(f"提示: 未发现 {ENV_FILE}, 字段留空. 可复制 .env.example 为 .env, 或直接点各行「浏览…」")
        self._cube_changed()  # .env 给了 CUBE_BIN 而 LOADER 留空时, 启动即带出默认加载器
        self._toggle_slot("fsbl"); self._toggle_slot("appli")  # 初始联动 disable 状态
        self._drain()

    # ---- 镜像槽卡片 ----
    def _slot_card(self, parent, row, kind):
        spec = SLOT_SPEC[kind]
        card = ttk.LabelFrame(parent, text=f"镜像槽 · {spec['label']}", padding=8)
        card.grid(row=row, column=0, sticky="ew", pady=4)
        rr = 0
        chk = ttk.Checkbutton(card, text="启用此镜像 (参与一键烧录)", variable=self.en[kind],
                              command=lambda k=kind: self._toggle_slot(k))
        chk.grid(row=rr, column=0, columnspan=3, sticky="w")
        self.slot_widgets[kind].append(chk)
        rr += 1
        rr = self._file_row(card, rr, f"{spec['label']} ELF", f"{kind}_elf",
                            lambda k=kind: filedialog.askopenfilename(
                                initialdir=PROJECT_ROOT,
                                filetypes=[("ELF", "*.elf"), ("所有文件", "*.*")]),
                            slot=kind)
        rr = self._entry_row(card, rr, "烧录地址", f"{kind}_offset", slot=kind)
        card.columnconfigure(1, weight=1)
        return row + 1

    def _toggle_slot(self, kind):
        """启用勾选变化时, 联动该槽输入控件的可用状态."""
        on = self.en[kind].get()
        # chk 自身不禁用; 其余输入控件随勾选禁用
        for w in self.slot_widgets[kind]:
            if isinstance(w, ttk.Checkbutton):
                continue
            try:
                w.configure(state="normal" if on else "disabled")
            except tk.TclError:
                pass
            w.event_generate("<Configure>")  # 触发 placeholder 重算(禁用时隐藏提示)

    # ---- 灰色 placeholder ----
    def _attach_placeholder(self, widget, key):
        hint = tk.Label(widget, text=PLACEHOLDERS[key], foreground="#999999",
                        bg="white", anchor="w")

        def fit(*_):
            # 提示框尺寸钉死在输入框内边距之内, 文字超出被裁切, 不会画出框外
            left, top, right, bottom = 4, 2, 4, 2
            hint.configure(width=0)
            w = max(widget.winfo_width() - left - right, 1)
            h = max(widget.winfo_height() - top - bottom, 1)
            hint.place(x=left, y=top, width=w, height=h)

        def refresh(*_):
            if widget.cget("state") == "disabled":
                hint.place_forget()
                return
            show = (not widget.get()) and widget.focus_get() is not widget
            if show:
                fit()
            else:
                hint.place_forget()

        widget.bind("<FocusIn>", refresh)
        widget.bind("<FocusOut>", refresh)
        widget.bind("<KeyRelease>", refresh)
        widget.bind("<Configure>", lambda _e: refresh())  # 缩放时重算尺寸, 但仍须满足"值为空且未聚焦"
        widget.bind("<Button-1>", lambda e: (widget.focus_set(), "break"))
        hint.bind("<Button-1>", lambda e: (widget.event_generate("<Button-1>"), widget.focus_set()))
        self.var[key].trace_add("write", refresh)
        self._hints.append((widget, hint))
        widget.after_idle(refresh)

    def _file_row(self, parent, row, label, key, picker, on_change=None, slot=None):
        ttk.Label(parent, text=label).grid(row=row, column=0, sticky="w")
        e = ttk.Entry(parent, textvariable=self.var[key])
        e.grid(row=row, column=1, sticky="ew", padx=4, pady=2)
        self._attach_placeholder(e, key)
        if slot:
            self.slot_widgets[slot].append(e)
        if on_change:
            e.bind("<FocusOut>", lambda _e: on_change(), add="+")

        def do():
            v = picker()
            if v:
                self.var[key].set(v)
                if on_change:
                    on_change()
        b = ttk.Button(parent, text="浏览…", width=8, command=do)
        b.grid(row=row, column=2)
        if slot:
            self.slot_widgets[slot].append(b)
        return row + 1

    def _entry_row(self, parent, row, label, key, slot=None):
        ttk.Label(parent, text=label).grid(row=row, column=0, sticky="w")
        e = ttk.Entry(parent, textvariable=self.var[key])
        e.grid(row=row, column=1, sticky="ew", padx=4, pady=2)
        self._attach_placeholder(e, key)
        if slot:
            self.slot_widgets[slot].append(e)
        return row + 1

    # ---- .stldr 随 CubeProgrammer 目录联动 ----
    def _cube_changed(self):
        cube, cur = self.var["cube_bin"].get().strip(), self.var["loader"].get().strip()
        want = str(Path(cube) / "ExternalLoader" / DEFAULT_LOADER_NAME) if cube else ""
        # 只补空值或失效的默认路径, 不覆盖用户自选的加载器
        if want and (not cur or ("ExternalLoader" in cur and not Path(cur).is_file())):
            self.var["loader"].set(want)

    # ---- 执行 / 日志 (跨线程一律走队列, 不在工作线程碰 Tk) ----
    def log(self, msg):
        self.q.put(str(msg))

    def _drain(self):
        try:
            while True:
                msg = self.q.get_nowait()
                if msg == UNLOCK:
                    self._unlock()
                    continue
                self.txt.configure(state="normal")
                self.txt.insert("end", time.strftime("[%H:%M:%S] "), "ts")  # 每行加时间戳
                self._insert_ansi(msg)
                self.txt.see("end")
                self.txt.configure(state="disabled")
        except queue.Empty:
            pass
        self.root.after(80, self._drain)

    def _insert_ansi(self, msg):
        """把带 ANSI 颜色码的一行拆成 (文字, 标签) 段插入; 未知码只丢控制序列不丢文字."""
        fg, bold, bg = None, False, None  # 每条日志独立, 不跨行残留
        pos = 0
        while m := SGR_RE.search(msg, pos):
            if m.start() > pos:
                self.txt.insert("end", msg[pos:m.start()], self._tags(fg, bold, bg))
            params = [int(x) for x in m.group(1).split(";") if x != ""] or [0]
            i = 0
            while i < len(params):
                p = params[i]
                if p == 0:
                    fg, bold, bg = None, False, None
                elif p == 1:
                    bold = True
                elif p == 22:
                    bold = False
                elif 30 <= p <= 37:
                    fg = p - 30
                elif 40 <= p <= 47:
                    bg = p - 40
                elif p in (39, 49):
                    fg = bg = None if p == 39 else bg
                i += 1
                if p == 38 and i < len(params) and params[i] == 5:
                    i += 2  # 256 色: 跳过颜色号, 用默认前景
            pos = m.end()
        if pos < len(msg):
            self.txt.insert("end", msg[pos:], self._tags(fg, bold, bg))
        self.txt.insert("end", "\n")

    @staticmethod
    def _tags(fg, bold, bg):
        tags = []
        if fg is not None:
            tags.append(f"ansi{fg}b" if bold else f"ansi{fg}")  # 亮色用*b调色板
        if bg is not None and fg is None:
            tags.append(f"ansi{bg}")  # 工具几乎不用背景色; 借用同色板兜底
        if bold:
            tags.append("ansi_b")
        return tags or None

    def _start(self, mode):
        if self.busy:
            return
        cfg = {k: v.get().strip() for k, v in self.var.items()}
        cfg["erase"] = self.erase.get()
        cfg["en_fsbl"] = self.en["fsbl"].get()
        cfg["en_appli"] = self.en["appli"].get()

        slots = [k for k in ("fsbl", "appli") if cfg[f"en_{k}"]]
        if mode in ("sign", "flash") and not slots:
            messagebox.showerror("未勾选镜像", "请至少勾选 FSBL 或 Appli 一个镜像槽")
            return

        # 各模式的必填项
        need = []
        if mode == "test":
            need = ["cube_bin", "port"]
        elif mode == "sign":
            need = ["cube_bin", "objcopy"] + [f"{k}_elf" for k in slots]
        else:  # flash
            need = ["cube_bin", "objcopy", "loader", "port", "map_base"]
            need += [f"{k}_elf" for k in slots] + [f"{k}_offset" for k in slots]
        for k in need:
            if not cfg.get(k):
                messagebox.showerror("缺少配置", f"「{PLACEHOLDERS[k].split(': ', 1)[-1]}」— 当前为空")
                return

        self.busy = True
        for b in (self.b_test, self.b_sign, self.b_flash):
            b.configure(state="disabled")
        threading.Thread(target=self._worker, args=(cfg, mode), daemon=True).start()

    def _worker(self, cfg, mode):
        try:
            Pipeline(cfg, self.log).run(mode)
        except Exception as e:  # noqa: BLE001 - GUI 兜底展示
            self.log(f"[错误] {e}")
        finally:
            self.q.put(UNLOCK)

    def _unlock(self):
        self.busy = False
        for b in (self.b_test, self.b_sign, self.b_flash):
            b.configure(state="normal")


def main():
    root = tk.Tk()
    configure_cjk_fonts(root)
    App(root)
    root.mainloop()


if __name__ == "__main__":
    main()
