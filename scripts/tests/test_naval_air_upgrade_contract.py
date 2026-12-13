from __future__ import annotations

import re
import tomllib
import unittest
from collections import deque
from pathlib import Path

from generated_scan import chunk_lines, scan_once

ROOT = Path(__file__).resolve().parents[2]

HOOKS = [
    {
        "address": 0x82CF0034,
        "name": "ExhaustNavalAirUpgradeEligibility",
        "registers": ["r6"],
        "jump_address_on_true": 0x82CF0064,
    },
    {
        "address": 0x82CF0058,
        "name": "ApplyNavalAirUpgradeEligibilityGate",
        "registers": ["r3", "r6"],
    },
    {
        "address": 0x82CD9134,
        "name": "ApplyNavalAirUpgradeAttackerArmText",
        "registers": ["r10", "r31"],
    },
    {
        "address": 0x82CD949C,
        "name": "ApplyNavalAirUpgradeDefenderArmText",
        "registers": ["r7", "r22"],
    },
    {
        "address": 0x82CD91F4,
        "name": "ApplyNavalAirUpgradeAttackerPopupGate",
        "registers": ["r4", "r31"],
    },
    {
        "address": 0x82CD957C,
        "name": "ApplyNavalAirUpgradeDefenderPopupGate",
        "registers": ["r5", "r22"],
    },
    {
        "address": 0x82CF479C,
        "name": "PickNavalAirUpgradeCandidate",
        "registers": ["r31", "r18", "r17", "r25", "r27"],
    },
    {
        "address": 0x82CF4730,
        "name": "ExtendNavalAirUpgradeList",
        "registers": ["r29", "r27", "r18", "r17"],
        "jump_address_on_true": 0x82CF46C8,
    },
    {
        "address": 0x82CF4950,
        "name": "ClearNavalAirUpgradePrompt",
        "registers": ["r1"],
    },
    {
        "address": 0x82E69324,
        "name": "ApplyNavalAirUpgradeText",
        "registers": ["r5", "r10", "r24"],
    },
    {
        "address": 0x821BCBB4,
        "name": "ApplyNavalAirUpgradeIcon",
        "registers": ["r30", "r4"],
        "jump_address_on_true": 0x821BCC60,
    },
    {
        "address": 0x82DECA1C,
        "name": "ExtendNavalAirUpgradePanel",
        "registers": ["r31", "r30"],
        "jump_address_on_true": 0x82DEC940,
    },
    {
        "address": 0x82DEC978,
        "name": "LabelNavalAirUpgradePanel",
        "registers": ["r31", "r30", "r4", "r26", "r1"],
        "jump_address_on_true": 0x82DEC9FC,
    },
    {
        "address": 0x82CDABC4,
        "name": "ApplyNavalAirUpgradeAttackPercent",
        "registers": ["r3", "r26", "r29", "r25", "r30", "r1"],
    },
    {
        "address": 0x82CDAC18,
        "name": "ApplyNavalAirUpgradeDefensePercent",
        "registers": ["r3", "r25", "r30", "r26", "r29", "r1"],
    },
    {
        "address": 0x82CDA0D4,
        "name": "ApplyNavalAirUpgradeAttackerSupport",
        "registers": ["r14", "r30", "r29"],
    },
    {
        "address": 0x82CDA190,
        "name": "ApplyNavalAirUpgradeDefenderSupport",
        "registers": ["r14", "r30", "r29"],
    },
    {
        "address": 0x82CE0764,
        "name": "ApplyNavalAirUpgradeGrantMovement",
        "registers": ["r30", "r29"],
    },
    {
        "address": 0x82D208C4,
        "name": "ApplyNavalAirUpgradeRefillMovement",
        "registers": ["r31"],
    },
    {
        "address": 0x82D06DCC,
        "name": "ApplyNavalAirUpgradeDefenderChoice",
        "registers": ["r3", "r25", "r22", "r20"],
    },
    {
        "address": 0x82CF4AB8,
        "name": "NameNavalAirUpgradeUnit",
        "registers": ["r30", "r29"],
        "jump_address_on_true": 0x82CF4AC4,
    },
    {
        "address": 0x82CD8934,
        "name": "NoteNavalAirUpgradeCapture",
        "registers": ["r1", "r3", "r4", "r22"],
    },
    {
        "address": 0x82CDFAF0,
        "name": "ApplyNavalAirUpgradeCapture",
        "registers": ["r1", "r13", "fpscr"],
    },
    {
        "address": 0x82CD85E4,
        "name": "GrantNavalAirUpgradeFirstRank",
        "registers": ["r3", "r16"],
    },
    {
        "address": 0x82CD8BD0,
        "name": "GrantNavalAirUpgradeSecondRank",
        "registers": ["r3", "r22"],
    },
]

# Each window is the displaced instruction comment, the hook call, and the
# lines that follow it.
EXPECTED_WINDOWS = {
    "ExhaustNavalAirUpgradeEligibility": (
        "\t// bge cr6,0x82cf0064\n"
        "\tif (!ctx.cr6.lt) goto loc_82CF0064;\n"
        "\t// addi r10,r7,1\n"
        "\tif (ExhaustNavalAirUpgradeEligibility(ctx.r6)) {\n"
        "\t\tgoto loc_82CF0064;\n"
        "\t}\n"
        "\telse {\n"
        "\t}\n"
        "\tctx.r10.s64 = ctx.r7.s64 + 1;\n"
    ),
    "ApplyNavalAirUpgradeEligibilityGate": (
        "\t// rlwinm r3,r4,0,29,30\n"
        "\tctx.r3.u64 = __builtin_rotateleft64(ctx.r4.u32 | (ctx.r4.u64 << 32), 0) & 0x6;\n"
        "\t// cmpwi cr6,r3,0\n"
        "\tApplyNavalAirUpgradeEligibilityGate(ctx.r3, ctx.r6);\n"
        "\tctx.cr6.compare<int32_t>(ctx.r3.s32, 0, ctx.xer);\n"
        "\t// li r3,1\n"
        "\tctx.r3.s64 = 1;\n"
    ),
    "ApplyNavalAirUpgradeAttackerArmText": (
        "\t// cmpwi cr6,r10,0\n"
        "\tApplyNavalAirUpgradeAttackerArmText(ctx.r10, ctx.r31);\n"
        "\tctx.cr6.compare<int32_t>(ctx.r10.s32, 0, ctx.xer);\n"
    ),
    "ApplyNavalAirUpgradeDefenderArmText": (
        "\t// cmpwi cr6,r7,0\n"
        "\tApplyNavalAirUpgradeDefenderArmText(ctx.r7, ctx.r22);\n"
        "\tctx.cr6.compare<int32_t>(ctx.r7.s32, 0, ctx.xer);\n"
    ),
    "ApplyNavalAirUpgradeAttackerPopupGate": (
        "\t// rlwinm r4,r5,0,29,30\n"
        "\tctx.r4.u64 = __builtin_rotateleft64(ctx.r5.u32 | (ctx.r5.u64 << 32), 0) & 0x6;\n"
        "\t// cmpwi cr6,r4,0\n"
        "\tApplyNavalAirUpgradeAttackerPopupGate(ctx.r4, ctx.r31);\n"
        "\tctx.cr6.compare<int32_t>(ctx.r4.s32, 0, ctx.xer);\n"
        "\t// bne cr6,0x82cd92a8\n"
        "\tif (!ctx.cr6.eq) goto loc_82CD92A8;\n"
    ),
    "ApplyNavalAirUpgradeDefenderPopupGate": (
        "\t// rlwinm r5,r6,0,29,30\n"
        "\tctx.r5.u64 = __builtin_rotateleft64(ctx.r6.u32 | (ctx.r6.u64 << 32), 0) & 0x6;\n"
        "\t// cmpwi cr6,r5,0\n"
        "\tApplyNavalAirUpgradeDefenderPopupGate(ctx.r5, ctx.r22);\n"
        "\tctx.cr6.compare<int32_t>(ctx.r5.s32, 0, ctx.xer);\n"
        "\t// bne cr6,0x82cd9620\n"
        "\tif (!ctx.cr6.eq) goto loc_82CD9620;\n"
    ),
    "PickNavalAirUpgradeCandidate": (
        "\t// cmpwi cr6,r31,6\n"
        "\tPickNavalAirUpgradeCandidate(ctx.r31, ctx.r18, ctx.r17, ctx.r25, ctx.r27);\n"
        "\tctx.cr6.compare<int32_t>(ctx.r31.s32, 6, ctx.xer);\n"
        "\t// bge cr6,0x82cf47e8\n"
        "\tif (!ctx.cr6.lt) goto loc_82CF47E8;\n"
    ),
    "ExtendNavalAirUpgradeList": (
        "\t// cmpwi cr6,r29,9\n"
        "\tif (ExtendNavalAirUpgradeList(ctx.r29, ctx.r27, ctx.r18, ctx.r17)) {\n"
        "\t\tgoto loc_82CF46C8;\n"
        "\t}\n"
        "\telse {\n"
        "\t}\n"
        "\tctx.cr6.compare<int32_t>(ctx.r29.s32, 9, ctx.xer);\n"
    ),
    "ClearNavalAirUpgradePrompt": (
        "\t// addi r1,r1,304\n"
        "\tClearNavalAirUpgradePrompt(ctx.r1);\n"
        "\tctx.r1.s64 = ctx.r1.s64 + 304;\n"
    ),
    "ApplyNavalAirUpgradeText": (
        "\t// lwz r5,0(r3)\n"
        "\tctx.r5.u64 = REX_LOAD_U32(ctx.r3.u32 + 0);\n"
        "\t// lwz r3,0(r21)\n"
        "\tApplyNavalAirUpgradeText(ctx.r5, ctx.r10, ctx.r24);\n"
        "\tctx.r3.u64 = REX_LOAD_U32(ctx.r21.u32 + 0);\n"
        "\t// bl 0x82d3aaf0\n"
    ),
    "ApplyNavalAirUpgradeIcon": (
        "\t// cmplwi cr6,r30,8\n"
        "\tif (ApplyNavalAirUpgradeIcon(ctx.r30, ctx.r4)) {\n"
        "\t\tgoto loc_821BCC60;\n"
        "\t}\n"
        "\telse {\n"
        "\t}\n"
        "\tctx.cr6.compare<uint32_t>(ctx.r30.u32, 8, ctx.xer);\n"
    ),
    "ExtendNavalAirUpgradePanel": (
        "\t// cmplwi cr6,r31,9\n"
        "\tif (ExtendNavalAirUpgradePanel(ctx.r31, ctx.r30)) {\n"
        "\t\tgoto loc_82DEC940;\n"
        "\t}\n"
        "\telse {\n"
        "\t}\n"
        "\tctx.cr6.compare<uint32_t>(ctx.r31.u32, 9, ctx.xer);\n"
    ),
    "LabelNavalAirUpgradePanel": (
        "\t// bgt cr6,0x82deca04\n"
        "\tif (LabelNavalAirUpgradePanel(ctx.r31, ctx.r30, ctx.r4, ctx.r26, ctx.r1)) {\n"
        "\t\tgoto loc_82DEC9FC;\n"
        "\t}\n"
        "\telse {\n"
        "\t}\n"
        "\tif (ctx.cr6.gt) goto loc_82DECA04;\n"
    ),
    # The hooks sit after the native modifier call returns, so the hooks at the call
    # itself (unit_rules_hooks.toml) stay in force.
    "ApplyNavalAirUpgradeAttackPercent": (
        "\tctx.lr = 0x82CDABC0;\n"
        "\tsub_82CFC0A8(ctx, base);\n"
        "\t// mr r11,r14\n"
        "\tctx.r11.u64 = ctx.r14.u64;\n"
        "\t// add r31,r3,r16\n"
        "\tApplyNavalAirUpgradeAttackPercent(ctx.r3, ctx.r26, ctx.r29, ctx.r25, ctx.r30, ctx.r1);\n"
        "\tctx.r31.u64 = ctx.r3.u64 + ctx.r16.u64;\n"
    ),
    "ApplyNavalAirUpgradeDefensePercent": (
        "\tctx.lr = 0x82CDAC14;\n"
        "\tsub_82CFBED0(ctx, base);\n"
        "\t// mr r11,r14\n"
        "\tctx.r11.u64 = ctx.r14.u64;\n"
        "\t// add r29,r3,r17\n"
        "\tApplyNavalAirUpgradeDefensePercent(ctx.r3, ctx.r25, ctx.r30, ctx.r26, ctx.r29, ctx.r1);\n"
        "\tctx.r29.u64 = ctx.r3.u64 + ctx.r17.u64;\n"
    ),
    "ApplyNavalAirUpgradeAttackerSupport": (
        "\t// addi r6,r11,4\n"
        "\tctx.r6.s64 = ctx.r11.s64 + 4;\n"
        "\t// divw r11,r14,r6\n"
        "\tApplyNavalAirUpgradeAttackerSupport(ctx.r14, ctx.r30, ctx.r29);\n"
        "\tctx.r11.u64 = uint32_t((ctx.r6.s32 && !(ctx.r14.s32 == INT32_MIN && ctx.r6.s32 == -1)) ? ctx.r14.s32 / ctx.r6.s32 : 0);\n"
        "\t// lwz r14,192(r1)\n"
    ),
    "ApplyNavalAirUpgradeDefenderSupport": (
        "\t// addi r5,r11,4\n"
        "\tctx.r5.s64 = ctx.r11.s64 + 4;\n"
        "\t// divw r11,r14,r5\n"
        "\tApplyNavalAirUpgradeDefenderSupport(ctx.r14, ctx.r30, ctx.r29);\n"
        "\tctx.r11.u64 = uint32_t((ctx.r5.s32 && !(ctx.r14.s32 == INT32_MIN && ctx.r5.s32 == -1)) ? ctx.r14.s32 / ctx.r5.s32 : 0);\n"
        "\t// lwz r14,192(r1)\n"
    ),
    "ApplyNavalAirUpgradeGrantMovement": (
        "\t// addi r9,r10,3\n"
        "\tctx.r9.s64 = ctx.r10.s64 + 3;\n"
        "\t// stbx r9,r30,r11\n"
        "\tREX_STORE_U8(ctx.r30.u32 + ctx.r11.u32, ctx.r9.u8);\n"
        "loc_82CE0764:\n"
        "\t// addi r11,r28,12\n"
        "\tApplyNavalAirUpgradeGrantMovement(ctx.r30, ctx.r29);\n"
        "\tctx.r11.s64 = ctx.r28.s64 + 12;\n"
    ),
    "ApplyNavalAirUpgradeRefillMovement": (
        "\t// stbx r11,r31,r10\n"
        "\tREX_STORE_U8(ctx.r31.u32 + ctx.r10.u32, ctx.r11.u8);\n"
        "loc_82D208C4:\n"
        "\t// lwzx r10,r31,r22\n"
        "\tApplyNavalAirUpgradeRefillMovement(ctx.r31);\n"
        "\tctx.r10.u64 = REX_LOAD_U32(ctx.r31.u32 + ctx.r22.u32);\n"
    ),
    "ApplyNavalAirUpgradeDefenderChoice": (
        "\tctx.lr = 0x82D06DCC;\n"
        "\tsub_82CFBED0(ctx, base);\n"
        "\t// addi r11,r31,28\n"
        "\tApplyNavalAirUpgradeDefenderChoice(ctx.r3, ctx.r25, ctx.r22, ctx.r20);\n"
        "\tctx.r11.s64 = ctx.r31.s64 + 28;\n"
    ),
    "NameNavalAirUpgradeUnit": (
        "\t// cmpwi cr6,r30,9\n"
        "\tif (NameNavalAirUpgradeUnit(ctx.r30, ctx.r29)) {\n"
        "\t\tgoto loc_82CF4AC4;\n"
        "\t}\n"
        "\telse {\n"
        "\t}\n"
        "\tctx.cr6.compare<int32_t>(ctx.r30.s32, 9, ctx.xer);\n"
    ),
    # The kill of the defender, with the defender player and slot already in r3 and r4.
    "NoteNavalAirUpgradeCapture": (
        "\t// mr r4,r31\n"
        "\tctx.r4.u64 = ctx.r31.u64;\n"
        "\t// bl 0x82d02390\n"
        "\tNoteNavalAirUpgradeCapture(ctx.r1, ctx.r3, ctx.r4, ctx.r22);\n"
        "\tctx.lr = 0x82CD8938;\n"
        "\tsub_82D02390(ctx, base);\n"
    ),
    # After the only call of sub_82CD7A60, ahead of the branch on its result.
    "ApplyNavalAirUpgradeCapture": (
        "\tctx.lr = 0x82CDFAEC;\n"
        "\tsub_82CD7A60(ctx, base);\n"
        "\t// cmpwi cr6,r3,0\n"
        "\tEndCustomAchievementCombatResult(ctx.r1, ctx.r3);\n"
        "\tctx.cr6.compare<int32_t>(ctx.r3.s32, 0, ctx.xer);\n"
        "\t// beq cr6,0x82ce16ac\n"
        "\tApplyNavalAirUpgradeCapture(ctx.r1, ctx.r13, ctx.fpscr);\n"
        "\tif (ctx.cr6.eq) goto loc_82CE16AC;\n"
    ),
    # Right after the Elite eligibility call: r3 is its result and r16 and r22 are the
    # unit record offsets of the two rank blocks, neither written since the function began.
    "GrantNavalAirUpgradeFirstRank": (
        "\tctx.lr = 0x82CD85E4;\n"
        "\tsub_82CEFF98(ctx, base);\n"
        "\t// cmpwi cr6,r3,0\n"
        "\tGrantNavalAirUpgradeFirstRank(ctx.r3, ctx.r16);\n"
        "\tctx.cr6.compare<int32_t>(ctx.r3.s32, 0, ctx.xer);\n"
        "\t// bne cr6,0x82cd8604\n"
        "\tif (!ctx.cr6.eq) goto loc_82CD8604;\n"
    ),
    "GrantNavalAirUpgradeSecondRank": (
        "\tctx.lr = 0x82CD8BD0;\n"
        "\tsub_82CEFF98(ctx, base);\n"
        "\t// cmpwi cr6,r3,0\n"
        "\tGrantNavalAirUpgradeSecondRank(ctx.r3, ctx.r22);\n"
        "\tctx.cr6.compare<int32_t>(ctx.r3.s32, 0, ctx.xer);\n"
        "\t// bne cr6,0x82cd8bf0\n"
        "\tif (!ctx.cr6.eq) goto loc_82CD8BF0;\n"
    ),
}
WINDOW_LINES_BEFORE = {
    "ExhaustNavalAirUpgradeEligibility": 3,
    "ApplyNavalAirUpgradeEligibilityGate": 3,
    "ApplyNavalAirUpgradeAttackerArmText": 1,
    "ApplyNavalAirUpgradeDefenderArmText": 1,
    "ApplyNavalAirUpgradeAttackerPopupGate": 3,
    "ApplyNavalAirUpgradeDefenderPopupGate": 3,
    "PickNavalAirUpgradeCandidate": 1,
    "ExtendNavalAirUpgradeList": 1,
    "ClearNavalAirUpgradePrompt": 1,
    "ApplyNavalAirUpgradeText": 3,
    "ApplyNavalAirUpgradeIcon": 1,
    "ExtendNavalAirUpgradePanel": 1,
    "LabelNavalAirUpgradePanel": 1,
    "ApplyNavalAirUpgradeAttackPercent": 5,
    "ApplyNavalAirUpgradeDefensePercent": 5,
    "ApplyNavalAirUpgradeAttackerSupport": 3,
    "ApplyNavalAirUpgradeDefenderSupport": 3,
    "ApplyNavalAirUpgradeGrantMovement": 6,
    "ApplyNavalAirUpgradeRefillMovement": 4,
    "ApplyNavalAirUpgradeDefenderChoice": 3,
    "NameNavalAirUpgradeUnit": 1,
    "NoteNavalAirUpgradeCapture": 3,
    "ApplyNavalAirUpgradeCapture": 6,
    "GrantNavalAirUpgradeFirstRank": 3,
    "GrantNavalAirUpgradeSecondRank": 3,
}
WINDOW_LINES_AFTER = {
    "ExhaustNavalAirUpgradeEligibility": 5,
    "ApplyNavalAirUpgradeEligibilityGate": 3,
    "ApplyNavalAirUpgradeAttackerArmText": 1,
    "ApplyNavalAirUpgradeDefenderArmText": 1,
    "ApplyNavalAirUpgradeAttackerPopupGate": 3,
    "ApplyNavalAirUpgradeDefenderPopupGate": 3,
    "PickNavalAirUpgradeCandidate": 3,
    "ExtendNavalAirUpgradeList": 5,
    "ClearNavalAirUpgradePrompt": 1,
    "ApplyNavalAirUpgradeText": 2,
    "ApplyNavalAirUpgradeIcon": 5,
    "ExtendNavalAirUpgradePanel": 5,
    "LabelNavalAirUpgradePanel": 5,
    "ApplyNavalAirUpgradeAttackPercent": 1,
    "ApplyNavalAirUpgradeDefensePercent": 1,
    "ApplyNavalAirUpgradeAttackerSupport": 2,
    "ApplyNavalAirUpgradeDefenderSupport": 2,
    "ApplyNavalAirUpgradeGrantMovement": 1,
    "ApplyNavalAirUpgradeRefillMovement": 1,
    "ApplyNavalAirUpgradeDefenderChoice": 1,
    "NameNavalAirUpgradeUnit": 5,
    "NoteNavalAirUpgradeCapture": 2,
    "ApplyNavalAirUpgradeCapture": 1,
    "GrantNavalAirUpgradeFirstRank": 3,
    "GrantNavalAirUpgradeSecondRank": 3,
}

# The counts are the branches into each label the effect hooks must not be reached through.
BRANCH_INS = {
    "loc_82CE0764": 1,
    "loc_82D208C4": 1,
    "loc_82CDA0D4": 0,
    "loc_82CDA190": 0,
    "loc_82CDABC4": 0,
    "loc_82CDAC18": 0,
    "loc_82D06DCC": 0,
}
# Registers a bridge function writes. The displaced instruction runs after the call, so
# one that also writes the register would discard the bridge's value. Hooks with a jump
# are left out: their displaced instruction is skipped when the bridge writes.
HOOK_OUTPUTS = {
    "ApplyNavalAirUpgradeEligibilityGate": ["r3"],
    "ApplyNavalAirUpgradeAttackerArmText": ["r10"],
    "ApplyNavalAirUpgradeDefenderArmText": ["r7"],
    "ApplyNavalAirUpgradeAttackerPopupGate": ["r4"],
    "ApplyNavalAirUpgradeDefenderPopupGate": ["r5"],
    "PickNavalAirUpgradeCandidate": ["r31", "r25"],
    "ApplyNavalAirUpgradeText": ["r5"],
    "ApplyNavalAirUpgradeAttackPercent": ["r3"],
    "ApplyNavalAirUpgradeDefensePercent": ["r3"],
    "ApplyNavalAirUpgradeAttackerSupport": ["r14"],
    "ApplyNavalAirUpgradeDefenderSupport": ["r14"],
    "ApplyNavalAirUpgradeDefenderChoice": ["r3"],
}

# sub_82CD7A60 has one caller, so the capture hook after it sees every battle it settles.
MODIFIER_CALLS = re.compile(
    r"^\s*(sub_82CFC0A8|sub_82CFBED0|sub_82CD7A60)\(ctx, base\);"
)
EXPECTED_MODIFIER_CALLS = {"sub_82CFC0A8": 1, "sub_82CFBED0": 2, "sub_82CD7A60": 1}


def overwritten_outputs(window: str, name: str) -> list[str]:
    """Output registers the line after the hook call assigns, discarding the bridge's value."""
    lines = window.splitlines()
    call = next(i for i, line in enumerate(lines) if f"{name}(ctx." in line)
    displaced = lines[call + 1]
    return [
        register
        for register in HOOK_OUTPUTS.get(name, [])
        if re.match(rf"\s*ctx\.{register}\.[us]64 = ", displaced)
    ]


BRANCH_IN = re.compile(r"goto (" + "|".join(BRANCH_INS) + r");")


HOOK_NAMES = tuple(EXPECTED_WINDOWS)
HOOK_CALL = re.compile(r"^\s*(?:if \()?(" + "|".join(HOOK_NAMES) + r")\(ctx\.")


def scan_generated(paths):
    windows: dict[str, list[str]] = {name: [] for name in HOOK_NAMES}
    branch_ins = dict.fromkeys(BRANCH_INS, 0)
    calls = dict.fromkeys(EXPECTED_MODIFIER_CALLS, 0)
    for lines in chunk_lines(paths):
        previous: deque[str] = deque(maxlen=max(WINDOW_LINES_BEFORE.values()))
        for index, line in enumerate(lines):
            match = HOOK_CALL.search(line)
            if match:
                name = match.group(1)
                before = list(previous)[-WINDOW_LINES_BEFORE[name] :]
                after = lines[index + 1 : index + 1 + WINDOW_LINES_AFTER[name]]
                windows[name].append("".join([*before, line, *after]))
            for branch in BRANCH_IN.findall(line):
                branch_ins[branch] += 1
            call = MODIFIER_CALLS.match(line)
            if call:
                calls[call.group(1)] += 1
            previous.append(line)
    return windows, branch_ins, calls


# The package icon route: the prompt asks for ObjectIcons\UPGRADE_<key>.dds, the opener
# keeps the text after the last backslash, and the registered-source resolver serves
# that bare name, so a key in a mod archive resolves without a patched retail file.
ICON_APPEND_FUNCTION = "sub_821BCB88"
ICON_ROUTE_CALLS = {
    "sub_8222B170": ("sub_8222AB20", "sub_8222A320"),
    "sub_8222AB20": ("sub_82217C38",),
    "sub_82217C38": ("sub_821E2D10",),
    "sub_821D6EC0": ("sub_82D3CFD0",),
    "sub_82E806E0": ("sub_82D37DC0", "sub_82E80028"),
}
OPENER_FUNCTION = "sub_82E87B28"
OPENER_FALLBACK_LABEL = "loc_82E87BF4:"
OPENER_FALLBACK_CALLS = ["sub_822D6270", "sub_821D6EC0", "sub_82E806E0"]
ROUTE_FUNCTIONS = frozenset([ICON_APPEND_FUNCTION, OPENER_FUNCTION, *ICON_ROUTE_CALLS])
FUNCTION_START = re.compile(r"^DEFINE_REX_FUNC\((sub_[0-9A-F]+)\) \{")
CALL_LINE = re.compile(r"^\s*(sub_[0-9A-F]+)\(ctx, base\);")


def scan_icon_route(paths):
    """Collect the body lines of each route function and how often it is defined."""
    bodies: dict[str, list[str]] = {}
    definitions = dict.fromkeys(ROUTE_FUNCTIONS, 0)
    for lines in chunk_lines(paths):
        name = None
        for line in lines:
            start = FUNCTION_START.match(line)
            if start:
                name = start.group(1) if start.group(1) in ROUTE_FUNCTIONS else None
                if name:
                    definitions[name] += 1
                    bodies[name] = []
            elif name and line.startswith("}"):
                name = None
            elif name:
                bodies[name].append(line)
    return bodies, definitions


def calls_in(lines: list[str]) -> list[str]:
    return [match.group(1) for line in lines if (match := CALL_LINE.match(line))]


def function_body(source: str, signature: str) -> str:
    """The text of a top-level function from its signature to its closing brace."""
    start = source.index(signature)
    return source[start : source.index("\n}\n", start)]


class NavalAirUpgradeContractTests(unittest.TestCase):
    def test_hook_entries_and_registration(self) -> None:
        config = tomllib.loads(
            (ROOT / "config/naval_air_upgrade_hooks.toml").read_text(encoding="utf-8")
        )
        self.assertEqual(config, {"midasm_hook": HOOKS})
        manifest = tomllib.loads(
            (ROOT / "rerevved_manifest.toml").read_text(encoding="utf-8")
        )
        self.assertEqual(
            manifest["entrypoint"]["includes"].count(
                "config/naval_air_upgrade_hooks.toml"
            ),
            1,
        )

    def test_bridge_defines_every_hook_once(self) -> None:
        source = (ROOT / "src/naval_air_upgrade_hooks.cpp").read_text(encoding="utf-8")
        for hook in HOOKS:
            returns = "bool" if "jump_address_on_true" in hook else "void"
            self.assertEqual(
                len(re.findall(rf"(?m)^{returns} {hook['name']}\(", source)), 1
            )
        self.assertEqual(source.count("REXCVAR_DEFINE_"), 0)

    def test_kind_is_bound_in_schema_order(self) -> None:
        host = (ROOT / "src/mod_script_rules.cpp").read_text(encoding="utf-8")
        schema = host.split("const Schema schemas[] = {", 1)[1].split("};", 1)[0]
        self.assertIn(
            '{ "naval_air_upgrade", { "class", "slot", "name", "moniker", '
            '"description", "icon", "effect", "amount" } }',
            schema,
        )
        self.assertEqual(
            re.findall(r'^\s*\{ "([a-z_]+)", \{', schema, re.M)[15],
            "naval_air_upgrade",
        )
        self.assertIn("case 15:", host)
        bundle = (ROOT / "src/rules_bundle.cpp").read_text(encoding="utf-8")
        self.assertIn("Registry<naval_air_upgrade::Rule>", bundle)

    def test_generated_hooks_wrap_displaced_instruction_once(self) -> None:
        chunks, (windows, branch_ins, calls) = scan_once(
            "naval_air_upgrade", scan_generated
        )
        if not chunks or not any(windows.values()):
            self.skipTest("naval air upgrade hooks have not been generated")
        self.assertEqual(branch_ins, BRANCH_INS)
        self.assertEqual(calls, EXPECTED_MODIFIER_CALLS)
        for name in HOOK_OUTPUTS:
            with self.subTest(output_hook=name):
                self.assertEqual(overwritten_outputs(windows[name][0], name), [])
        for name, expected in EXPECTED_WINDOWS.items():
            with self.subTest(hook=name):
                self.assertEqual(len(windows[name]), 1)
                self.assertEqual(windows[name][0], expected)

    def test_package_icon_key_stays_out_of_the_pure_rules(self) -> None:
        hooks = (ROOT / "src/naval_air_upgrade_hooks.cpp").read_text(encoding="utf-8")
        self.assertIn('std::string("upgrade_") + rule.iconKey + ".dds"', hooks)
        self.assertEqual(hooks.count("IsModContentEntry("), 1)
        for name in ("naval_air_upgrade_rules.h", "naval_air_upgrade_rules.cpp"):
            source = (ROOT / "src" / name).read_text(encoding="utf-8")
            with self.subTest(source=name):
                self.assertNotIn("map_packs", source)
                self.assertNotIn("<rex/", source)

    def test_mod_archives_register_after_script_dispatch(self) -> None:
        app = (ROOT / "src/app.cpp").read_text(encoding="utf-8")
        self.assertEqual(app.count("RegisterModArchives("), 1)
        setup = function_body(app, "void App::OnPostSetup()")
        self.assertNotIn("RegisterModArchives(", setup)
        self.assertNotIn("ModContent", setup)
        launch = function_body(app, "void App::OnPostLaunchModule(")
        self.assertIn("RegisterModArchives(", launch)
        self.assertLess(
            launch.index("rex::ReXApp::OnPostLaunchModule(thread);"),
            launch.index("RegisterModArchives("),
        )
        # A mod is taken as active only from the catalog the script dispatch updated.
        self.assertIn("mod_catalog().Find(mod.id)", launch)
        self.assertIn("entry->active", launch)
        self.assertIn("before the guest main thread starts", launch)

    def test_mod_archive_is_added_only_after_the_active_and_retail_checks(
        self,
    ) -> None:
        hooks = (ROOT / "src/map_packs_hooks.cpp").read_text(encoding="utf-8")
        body = function_body(hooks, "void rerevved::map_packs::RegisterModArchives(")
        add = body.index("AddTitlePackage(")
        self.assertEqual(body.count("AddTitlePackage("), 1)
        for gate in ("SelectActiveMods(", "readBaseNames(", "SelectModArchives("):
            with self.subTest(gate=gate):
                self.assertEqual(body.count(gate), 1)
                self.assertLess(body.index(gate), add)
        self.assertIn("is not active", body)
        header = (ROOT / "src/map_packs.h").read_text(encoding="utf-8")
        declaration = header.split("void RegisterModArchives(", 1)[0]
        self.assertIn("before the guest main thread starts", declaration[-900:])

    def test_generated_icon_route_reaches_the_registered_sources(self) -> None:
        chunks, (bodies, definitions) = scan_once(
            "naval_air_upgrade_icon_route", scan_icon_route
        )
        if not chunks or not any(definitions.values()):
            self.skipTest("the guest code has not been generated")
        self.assertEqual(definitions, dict.fromkeys(ROUTE_FUNCTIONS, 1))
        for caller, callees in ICON_ROUTE_CALLS.items():
            for callee in callees:
                with self.subTest(caller=caller, callee=callee):
                    self.assertIn(callee, calls_in(bodies[caller]))

        # An empty typed lookup takes the fallback, which flattens the path to its last component.
        opener = bodies[OPENER_FUNCTION]
        label = next(
            i for i, line in enumerate(opener) if line.strip() == OPENER_FALLBACK_LABEL
        )
        before, after = opener[:label], opener[label + 1 :]
        self.assertIn("sub_82C92950", calls_in(before))
        self.assertIn("\tif (ctx.cr6.eq) goto loc_82E87BF4;\n", before)
        self.assertEqual(
            [call for call in calls_in(after) if call in OPENER_FALLBACK_CALLS],
            OPENER_FALLBACK_CALLS,
        )

        # The flattening call splits at the backslash, character 92.
        flatten = bodies["sub_821D6EC0"]
        split = flatten.index("\tsub_82D3CFD0(ctx, base);\n")
        separator = [line for line in flatten[:split] if "ctx.r5." in line]
        self.assertEqual(separator[-1], "\tctx.r5.s64 = 92;\n")

    def test_generated_icon_key_is_appended_from_r4_at_once(self) -> None:
        chunks, (bodies, definitions) = scan_once(
            "naval_air_upgrade_icon_route", scan_icon_route
        )
        if not chunks or not any(definitions.values()):
            self.skipTest("the guest code has not been generated")
        body = bodies[ICON_APPEND_FUNCTION]
        label = next(
            i for i, line in enumerate(body) if line.strip() == "loc_821BCC60:"
        )
        append = next(line for line in body[label + 1 :] if CALL_LINE.match(line))
        self.assertEqual(append, "\tsub_821B2A60(ctx, base);\n")
        # Nothing between the jump target and the append writes r4, so a published
        # key reaches the append unchanged and its buffer is not read again.
        window = body[label + 1 : body.index(append, label + 1)]
        self.assertEqual([line for line in window if "ctx.r4." in line], [])
        self.assertIn("\tctx.r3.u64 = ctx.r31.u64;\n", window)

    def test_output_check_catches_a_hook_before_its_own_register_write(self) -> None:
        before_load = (
            "\t// lwz r5,0(r3)\n"
            "\tApplyNavalAirUpgradeText(ctx.r5, ctx.r10, ctx.r24);\n"
            "\tctx.r5.u64 = REX_LOAD_U32(ctx.r3.u32 + 0);\n"
        )
        self.assertEqual(
            overwritten_outputs(before_load, "ApplyNavalAirUpgradeText"), ["r5"]
        )
        self.assertEqual(
            overwritten_outputs(
                EXPECTED_WINDOWS["ApplyNavalAirUpgradeText"],
                "ApplyNavalAirUpgradeText",
            ),
            [],
        )

    def test_text_hook_follows_the_native_name_load(self) -> None:
        window = EXPECTED_WINDOWS["ApplyNavalAirUpgradeText"]
        self.assertLess(
            window.index("lwz r5,0(r3)"), window.index("ApplyNavalAirUpgradeText(")
        )
        self.assertEqual(HOOKS[9]["address"], 0x82E69324)

    def test_effect_hook_addresses_are_unique_across_configs(self) -> None:
        owners: dict[int, list[str]] = {}
        for path in sorted((ROOT / "config").glob("*.toml")):
            config = tomllib.loads(path.read_text(encoding="utf-8"))
            for hook in config.get("midasm_hook", []):
                owners.setdefault(hook["address"], []).append(path.name)
        for hook in HOOKS:
            with self.subTest(hook=hook["name"]):
                self.assertEqual(
                    owners[hook["address"]], ["naval_air_upgrade_hooks.toml"]
                )


if __name__ == "__main__":
    unittest.main()
