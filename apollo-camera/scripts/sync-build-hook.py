#!/usr/bin/env python3
"""
sync-build-hook.py —— 重新生成 FSBL/makefile.targets 与 Appli/makefile.targets

为什么需要这个钩子
--------------------------------------------------------------------------------
CubeIDE 的 Debug/makefile 与各 subdir.mk 是 CDT 生成的，它只认识「生成那一刻
工程树里存在的源文件」。本项目把驱动放在仓库根（Drivers/<chip>、Components/<chip>），
靠 .project 的 linkedResources 挂进子工程。C5/C6 时代的 CDT 对 linked resource
的目录扫描并不可靠：C 编译器选项（-I）会跟着 .cproject 走，源文件清单却不一定补上，
结果就是「IDE 里能看到文件，构建时却没编」，链接期报 undefined reference。

makefile.targets 是 CubeIDE/CDT 留给用户的官方扩展点：Debug/makefile 的倒数第 2 行
（实测 FSBL/Debug/makefile:103、Appli/Debug/makefile:104）写着

    -include ../makefile.targets

`-include` 表示文件不存在也当成功，且这个文件不在 CDT 的管辖范围（不会每次
Generate Code 被覆盖），所以可以入库。我们在它里面做三件事：
  1. HOOK_WANTED —— 由 .project 的 linkedResources 推出的对象清单（全量声明）；
  2. HOOK_MISSING := $(filter-out $(OBJS),$(HOOK_WANTED)) —— 运行时只留下 IDE
     清单里真缺的那些，IDE 哪天学会自己编，这段自动变空，钩子自动失效；
  3. C_INCLUDE_PATH —— 把 .cproject 已配置、但 IDE 生成的 -I 里还没有的路径注入。
     GCC 认这个环境变量，搜索顺序在 -I 之后，不会盖掉工程自己的头文件，
     连 IDE 生成的旧规则（Core/Src/main.c 之类）也能找到新头，无需改 Debug/。

为什么写成生成器而不是手写
--------------------------------------------------------------------------------
手写这份文件有过一次实测教训：驱动从 FSBL 搬到 Appli 之后，FSBL 的
makefile.targets 还留着 20 个 vl53l9/tof 对象，于是 FSBL 继续把驱动编进引导镜像，
而它自己的 hal_conf.h 已经没有 I2C/DCMIPP 门 —— 搬家等于没搬完。生成器的输入是
.project / .cproject，所以「链接关系」与「构建钩子」不可能各说各话。

用法
--------------------------------------------------------------------------------
    python3 scripts/sync-build-hook.py            # 两个工程都再生
    python3 scripts/sync-build-hook.py --check    # 只比对，不写盘；有差异退出码 1

优先使用 Debug/ 中 IDE 生成的 subdir.mk；干净 checkout 则沿用已提交的
makefile.targets 中的编译模板。源文件映射始终使用相对 Debug/ 的路径，允许移动工程。
"""

from __future__ import annotations

import argparse
import os
import re
import sys
import xml.etree.ElementTree as ET

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PROJECTS = ("FSBL", "Appli")

PARENT_PREFIX = "PARENT-1-PROJECT_LOC/"


def fail(proj: str, msg: str) -> None:
    print(f"[错误] {proj}: {msg}", file=sys.stderr)
    sys.exit(1)


# ---------------------------------------------------------------------------
# 读 .project：linkedResources -> (工程内相对源路径, 仓库绝对路径)
# ---------------------------------------------------------------------------
def linked_sources(proj: str) -> list[tuple[str, str]]:
    pj = os.path.join(REPO, proj, ".project")
    if not os.path.isfile(pj):
        fail(proj, f"找不到 {pj}")
    root = ET.parse(pj).getroot()
    out: list[tuple[str, str]] = []
    for link in root.iter("link"):
        name = link.findtext("name") or ""
        uri = link.findtext("locationURI") or ""
        if not name.endswith(".c"):
            continue  # 只挂源文件；.h 之类不产生对象
        if uri.startswith(PARENT_PREFIX):
            abs_src = os.path.join(REPO, uri[len(PARENT_PREFIX):])
        elif uri.startswith("WORKSPACE_PATH/"):
            abs_src = os.path.join(REPO, proj, uri[len("WORKSPACE_PATH/"):])
        else:
            fail(proj, f"链接 {name} 的 locationURI 形态不认识：{uri}")
        out.append((name, os.path.normpath(abs_src)))
    return out


# ---------------------------------------------------------------------------
# 读 .cproject：某个 configuration 的 includePath 列表
# 顺序即 GCC 的搜索顺序，必须保持。
# ---------------------------------------------------------------------------
def cproject_includes(proj: str, config: str = "Debug") -> list[str]:
    cp = os.path.join(REPO, proj, ".cproject")
    if not os.path.isfile(cp):
        fail(proj, f"找不到 {cp}")
    root = ET.parse(cp).getroot()
    for cfg in root.iter("configuration"):
        if cfg.get("name") != config:
            continue
        out: list[str] = []
        seen: set[str] = set()
        # assembler 与 c.compiler 各有一份 includepaths 列表（实测 superClass 以
        # ".includepaths" 结尾）；这里按出现顺序合并去重，顺序即 GCC 搜索顺序。
        for opt in cfg.iter("option"):
            if not (opt.get("superClass") or "").endswith(".includepaths"):
                continue
            for v in opt.iter("listOptionValue"):
                val = v.get("value")
                if val and val not in seen:
                    seen.add(val)
                    out.append(val)
        if out:
            return out
    return []


# ---------------------------------------------------------------------------
# 读 Debug/ 里 IDE 已生成的信息：编译命令模板 + 它认识的 -I 集合
# ---------------------------------------------------------------------------
def ide_generated_flags(proj: str) -> tuple[str, set[str]]:
    debug = os.path.join(REPO, proj, "Debug")
    template = ""
    known: set[str] = set()
    for dirpath, _dirs, files in os.walk(debug):
        for fn in files:
            if not fn.endswith("subdir.mk"):
                continue
            with open(os.path.join(dirpath, fn), encoding="utf-8") as fh:
                text = fh.read()
            for m in re.finditer(r'^\t(arm-none-eabi-gcc "\$<" [^\n]*)$', text, re.M):
                # 逐字保留 IDE 的命令行，只在开头补输入占位符所需的写法
                if not template:
                    template = m.group(1)
            known.update(re.findall(r'-I([^\s"]+)', text))
    if not template:
        hook = os.path.join(REPO, proj, "makefile.targets")
        if os.path.isfile(hook):
            with open(hook, encoding="utf-8") as fh:
                match = re.search(r"^CC_TEMPLATE = (arm-none-eabi-gcc [^\n]+)$", fh.read(), re.M)
            if match:
                template = match.group(1)
                known.update(re.findall(r'-I([^\s"]+)', template))
        if not template:
            fail(proj, f"{proj}/Debug 与 makefile.targets 都没有可用的编译模板。"
                       "请先用 CubeIDE 生成构建文件，再运行本脚本。")
    # Debug/subdir.mk 可能来自上一次构建，不能固化上次的传感器型号。
    template = re.sub(r" -DAPOLLO_(?:SENSOR|VIDEO|H264)=\S+| \$\(APOLLO_SENSOR_FLAG\)", "", template)
    if proj == "Appli":
        template += " $(APOLLO_SENSOR_FLAG)"
    return template, known


def var_key(obj_rel: str) -> str:
    """./Drivers/vl53l9/vl53l9.o -> Drivers_vl53l9_vl53l9_o（与 make 里的 subst 一致）"""
    return obj_rel.lstrip("./").replace("/", "_").replace(".", "_")


def render(proj: str, project_name: str) -> str:
    srcs = linked_sources(proj)
    wanted = []
    srcmap: list[tuple[str, str]] = []
    for rel_name, abs_src in srcs:
        obj = "./" + os.path.dirname(rel_name) + "/" + os.path.basename(rel_name)[:-2] + ".o"
        obj = obj.replace("././", "./")
        wanted.append(obj)
        source = os.path.relpath(abs_src, os.path.join(REPO, proj, "Debug"))
        srcmap.append((obj, source.replace(os.sep, "/")))

    tmpl, known = ide_generated_flags(proj)
    incs = [i for i in cproject_includes(proj) if i not in known]

    lines: list[str] = []
    A = lines.append
    A("###############################################################################")
    A("# 自动生成，请勿手改。改完 .project / .cproject 之后重跑：")
    A("#     python3 scripts/sync-build-hook.py")
    A("# 生成器与理由见 scripts/sync-build-hook.py 头部注释；本文件入库，Debug/ 不入库。")
    A("#")
    A(f"# 工程：{project_name}")
    A("# 被 Debug/makefile 最后一行 `-include ../makefile.targets` 读入，CDT 不管辖此文件。")
    A("###############################################################################")
    A("")
    A("# .project 声明挂进工程的源文件对应的对象（含 IDE 已经认识的；下面按实际缺漏过滤）")
    if wanted:
        A("HOOK_WANTED := \\")
        for i, obj in enumerate(wanted):
            A(f"    {obj}" + (" \\" if i < len(wanted) - 1 else ""))
    else:
        A("HOOK_WANTED :=")
    A("")
    for obj, abs_src in srcmap:
        A(f"SRC_{var_key(obj)} := {abs_src}")
    A("")
    A("# .cproject 里已配置、但 IDE 生成的 -I 列表里还没有的 include 路径")
    A("# 用 C_INCLUDE_PATH 注入：GCC 认这个环境变量，且搜索顺序在 -I 之后，不会盖掉工程自己的头文件。")
    A("# 这样连 IDE 生成的旧规则（例如 Core/Src/main.c）也能找到新头，无需改 Debug/ 里的文件。")
    A("# 冒号分隔的字面量写在生成时做好，别在 make 里用 $(subst) 拼，空白处理太脆。")
    if incs:
        A("export C_INCLUDE_PATH := " + ":".join(incs))
    else:
        A("# （.cproject 的 include 已全部被 IDE 生成的 -I 覆盖，本行留空）")
        A("export C_INCLUDE_PATH :=")
    A("")
    A("# 编译命令模板：逐字取自 Debug/ 下 IDE 自己生成的 C 规则，保证标志位与本工程一致")
    A(f"CC_TEMPLATE = {tmpl}")
    A("")
    A("define HOOK_RULE")
    A("$(1): $(2) ../makefile.targets")
    A("\t@mkdir -p $$(dir $$@)")
    A("\t$$(CC_TEMPLATE)")
    A("endef")
    A("")
    A("# 只补 IDE 清单里真正缺的那些；IDE 一旦学会自己编，这里为空，整段自动失效")
    A("HOOK_MISSING := $(filter-out $(OBJS),$(HOOK_WANTED))")
    A("# USER_OBJS 出现在链接命令里（recipe 是执行时才展开的，所以这里 += 有效）")
    A("USER_OBJS += $(HOOK_MISSING)")
    A("# 再显式把它们挂成产物的依赖：规则的 prerequisite 是解析时展开的，")
    A("# 而 objects.mk 里的 USER_OBJS := 在本文件之前就被 CDT 置空了，只靠 += 不够稳")
    A("$(EXECUTABLES): $(HOOK_MISSING)")
    A("$(foreach o,$(HOOK_MISSING),$(eval $(call HOOK_RULE,$(o),$(SRC_$(subst .,_,$(subst /,_,$(patsubst ./%,%,$(o))))))))")
    A("-include $(HOOK_MISSING:.o=.d)")
    A("")
    A("# make clean 时把补进去的对象一并带走，避免陈旧 .o 混进下次链接")
    A("clean: hook-clean")
    A("hook-clean:")
    A("\t-$(RM) $(HOOK_MISSING) $(HOOK_MISSING:.o=.d) $(HOOK_MISSING:.o=.su) $(HOOK_MISSING:.o=.cyclo)")
    A(".PHONY: hook-clean")
    A("")
    if proj == "Appli":
        A("include ../../Components/spi_link/h264.mk")
        A("")
    return "\n".join(lines)


def project_label(proj: str) -> str:
    with open(os.path.join(REPO, proj, ".project"), encoding="utf-8") as fh:
        m = re.search(r"<name>([^<]+)</name>", fh.read())
    return m.group(1) if m else f"Apollo_base_{proj}"


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true",
                    help="只报告与现有文件是否一致，不写盘")
    args = ap.parse_args()

    rc = 0
    for proj in PROJECTS:
        text = render(proj, project_label(proj))
        dst = os.path.join(REPO, proj, "makefile.targets")
        old = open(dst, encoding="utf-8").read() if os.path.isfile(dst) else ""
        n_want = text.count("\n    ./")
        if old == text:
            print(f"[一致] {proj}/makefile.targets（HOOK_WANTED {n_want} 项，未改动）")
            continue
        if args.check:
            print(f"[过期] {proj}/makefile.targets 与 .project/.cproject 不符，需要再生")
            rc = 1
            continue
        with open(dst, "w", encoding="utf-8") as fh:
            fh.write(text)
        print(f"[写入] {proj}/makefile.targets（HOOK_WANTED {n_want} 项）")
    return rc


if __name__ == "__main__":
    sys.exit(main())
