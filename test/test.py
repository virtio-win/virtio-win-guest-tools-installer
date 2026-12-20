import os
import subprocess
import pytest
import msi_values

MSIx64_PATH = "../tmp/virtio-win-drivers-installer/virtio-win-gt-x64.msi"
MSIx86_PATH = "../tmp/virtio-win-drivers-installer/virtio-win-gt-x86.msi"
MSIarm64_PATH = "../tmp/virtio-win-drivers-installer/virtio-win-gt-arm64.msi"


def run_command(command):
    try:
        return subprocess.run(
            command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=True
        ).stdout.decode()
    except subprocess.CalledProcessError as e:
        raise Exception(
            "command: '{}' failed with '{}'".format(" ".join(e.cmd), e.stdout)
        )


class Table:
    def __init__(self, name, table_raw_content):
        self.name = name
        self.colum_names_to_index = self._map_colum_names_to_index(table_raw_content)
        self._parse_raw_content(table_raw_content[1:])

    def _map_colum_names_to_index(self, content):
        return dict(zip(range(len(content[0])), content[0]))

    def _parse_raw_content(self, content):
        self.rows = {}
        for row in content:
            self.rows[row[0]] = row[1:]

    def get_row(self, row_pk):
        return self.rows[row_pk]


class MSI(object):
    def __init__(self, msi_file, arch, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.msi_file = msi_file
        self.arch = arch

        if not os.path.exists(self.msi_file):
            pytest.fail("msi was not generated: %s" % os.path.abspath(self.msi_file))

        self.init_tables()

    def init_tables(self):
        def _get_table_list():
            return filter(
                lambda table: not table.startswith("_"),
                run_command(["msiinfo", "tables", self.msi_file]).splitlines(),
            )

        def _get_table_content(table_name):
            table_content = run_command(
                ["msiinfo", "export", self.msi_file, table_name]
            ).splitlines()
            return [row.split("\t") for row in [table_content[0]] + table_content[3:]]

        self.tables = {}
        msi_table_list = _get_table_list()
        for table_name in msi_table_list:
            table_content = _get_table_content(table_name)
            self.tables[table_name] = Table(table_name, table_content)

    def get_table(self, table_name):
        return self.tables.get(table_name)

    def get_arch(self):
        return self.arch


@pytest.fixture(scope="session")
def get_msis():
    msis = [MSI(MSIx64_PATH, "x64"), MSI(MSIx86_PATH, "x86")]
    # arm64 needs Libraries/arm64/DrvInstCA.dll to have been built, so it is only
    # checked when its MSI is there. x64 and x86 stay mandatory.
    if os.path.exists(MSIarm64_PATH):
        msis.append(MSI(MSIarm64_PATH, "arm64"))
    return msis


def _generic_msi_value_test(msis, table, expected):
    for msi in msis:
        msi_table = msi.get_table(table)
        expected_values = expected[msi.get_arch()]
        for comp_id in expected_values.keys():
            for val in expected_values[comp_id]:
                assert val in msi_table.get_row(comp_id)


def test_component_ids(get_msis):
    """
    To follow windows component rules we must make sure that the
    Component ID hasn't changed, if we do intend to change it,
    we must make sure to scheduale the majorupgrade early in the
    upgrade process and update the expected value
    """
    _, expected_values = msi_values.get_expected_componentids()
    _generic_msi_value_test(get_msis, "Component", expected_values)


def test_upgrade_code(get_msis):
    """
    Upgradecode is used by msi to detect previus product versions
    in general it shouldn't change, if it does change please make
    sure that the previus product get uninstalled first to prevent
    problems and update the expected value
    """
    _, expected_values = msi_values.get_expected_upgrade_code()
    _generic_msi_value_test(get_msis, "Property", expected_values)


def test_allusers(get_msis):
    _, expected_values = msi_values.get_expected_allusers_property()
    _generic_msi_value_test(get_msis, "Property", expected_values)


def test_old_wgt_uninstall_path(get_msis):
    _, expected_values = msi_values.get_expected_RegLocator()
    _generic_msi_value_test(get_msis, "RegLocator", expected_values)


def test_capability_marker_search_row(get_msis):
    """
    The marker search's RegLocator row, pinned POSITIONALLY per arch.
    WiX compiles this tree family's Type="raw" registry searches to
    Type 18 on x64 and Type 2 on x86 - a three-generation systematic
    split (the rounds 27/28/29 x86 dumps show Type 2 for every legacy
    raw search). On x86 the Type value aliases Root (both are 2), so a
    membership assert cannot tell a Root/Type flip from the other
    column - the whole row is compared exactly instead, and ANY drift
    (Root, Key, Name, or Type, in either arch, in either direction)
    fails. A different Type would silently change what AppSearch
    resolves the marker into; a different Root reads the wrong
    registry view.
    """
    expected_rows = {
        "x64": ["2", r"SOFTWARE\RedHat\Virtio-Win", "InPlaceCapable", "18"],
        "x86": ["2", r"SOFTWARE\RedHat\Virtio-Win", "InPlaceCapable", "2"],
        "arm64": ["2", r"SOFTWARE\RedHat\Virtio-Win", "InPlaceCapable", "18"],
    }
    for msi in get_msis:
        row = msi.get_table("RegLocator").get_row("InPlaceCapableSearch")
        assert row == expected_rows[msi.get_arch()], (
            "the capability marker search row is %r, expected %r (arch %s)"
            % (row, expected_rows[msi.get_arch()], msi.get_arch())
        )


def _get_raw_table_rows(msi, table_name):
    """
    Every row of a table, verbatim. The Table class keys rows by their
    first column, which collapses composite-key tables (FeatureComponents,
    Upgrade) to their LAST row - the tests below need every row.
    """
    table_content = run_command(
        ["msiinfo", "export", msi.msi_file, table_name]
    ).splitlines()
    return [row.split("\t") for row in table_content[3:]]


def test_capability_marker_registry_row(get_msis):
    """
    The in-place capability marker (RHEL-317640) must be a registry write
    under a version-free key: the next product's AppSearch resolves it
    into VIO_INPLACE_CAPABLE, so the exact key and name are the wire
    format of the hop classification. See msi_values for the full pin.
    """
    _, expected_values = msi_values.get_expected_capability_marker_registry()
    _generic_msi_value_test(get_msis, "Registry", expected_values)


def test_marker_lives_in_mandatory_core_feature(get_msis):
    """
    The marker component is a product-level declaration: it rides the
    hidden, cannot-be-set-absent root feature (FE_core_product), so
    every install writes it whatever the feature selection is - and it
    must NOT be a member of the NetKVM feature, whose absence under
    the old design silently dropped capability. The component is
    pinned to the core feature and nowhere else; the feature row is
    pinned to hidden and install level 1, and to the
    UI-disallow-absent attribute - any of those regressing makes 'the
    marker is always written' false again.

    The hidden pin is the compiled value 0, not 2: in this WiX 6
    pipeline 'hidden' compiles to Feature.Display = 0, which the MSI
    Feature-table semantics define as "not displayed", while values
    >= 2 are display-order positions (the ordinary features of this
    package carry 2, 4, 6, ...). Verified two ways against the
    round-31 final114 build: the built table shows FE_core_product at
    Display 0 with every sibling on an order value, and a standalone
    micro-package built by the round-31 builder confirmed the WiX 6
    hidden->0 mapping in isolation. A pin against '2' - the
    collapsed-visible number - would false-fail this tree forever and
    read as a demand to make the feature VISIBLE.
    """
    for msi in get_msis:
        rows = [tuple(r) for r in _get_raw_table_rows(msi, "FeatureComponents")]
        marker_rows = [r for r in rows if r[1] == "CMP_inplace_capability"]
        assert ("FE_core_product", "CMP_inplace_capability") in rows, (
            "the in-place capability marker component is not a member of "
            "the mandatory core feature (FE_core_product): %s" % msi.msi_file
        )
        assert ("FE_network_driver", "CMP_inplace_capability") not in rows, (
            "the marker component is back under the NetKVM feature - its "
            "existence must not depend on any driver feature: %s" % msi.msi_file
        )
        assert len(marker_rows) == 1, (
            "the marker component is a member of more than one feature: %s"
            % [r for r in marker_rows]
        )
        # The derivation CA hardcodes L"FE_network_driver" as the feature
        # it asks MsiQueryFeatureState about (CustomAction.cpp) - the one
        # load-bearing constant that lives across artifacts. If a feature
        # rename ever removes this row, every upgrade silently fail-closes
        # to the field verdict forever (the query answers UNKNOWN), so the
        # row's existence is pinned here in the same test that pins the
        # marker's placement.
        assert msi.get_table("Feature").get_row("FE_network_driver") is not None, (
            "the FE_network_driver feature row vanished - DeriveInPlaceHop's "
            "hardcoded MsiQueryFeatureState target no longer exists: %s"
            % msi.msi_file
        )
        feature_row = msi.get_table("Feature").get_row("FE_core_product")
        display = feature_row[3]
        level = feature_row[4]
        attributes = feature_row[6]
        assert display == "0", (
            "FE_core_product is displayed in the feature tree (Display %r) "
            "- a displayed feature invites deselection; WiX 'hidden' "
            "compiles to 0 (not displayed) in this pipeline, and the "
            "marker must be written by something the user cannot see "
            "or uncheck" % display
        )
        assert level == "1", (
            "FE_core_product install level is %r, expected '1' (install by "
            "default)" % level
        )
        assert int(attributes) & 16 == 16, (
            "FE_core_product Feature attributes = %s - the "
            "msidbFeatureAttributesUIDisallowAbsent bit (16) is missing, "
            "so a UI could set the feature absent" % attributes
        )


def test_inplace_hop_custom_action_row(get_msis):
    """
    CA_DeriveInPlaceHop is the immediate DLL custom action that turns
    the marker search result PLUS the related products' feature states
    into the VIO_INPLACE_HOP verdict: Type 1 (in-script DLL call) from
    the ConfManagementDll binary, entry point DeriveInPlaceHop. And
    the type-51 property-assignment mechanism is DEAD: no action of
    that type may set VIO_INPLACE_HOP any more, whether under the old
    name or a renamed one - a resurrected type-51 row would silently
    drop the MsiQueryFeatureState half of the classification.
    """
    _, expected_values = msi_values.get_expected_inplace_hop_custom_action()
    _generic_msi_value_test(get_msis, "CustomAction", expected_values)
    for msi in get_msis:
        ca_table = msi.get_table("CustomAction")
        assert "CA_SetVioInPlaceHop" not in ca_table.rows, (
            "the type-51 CA_SetVioInPlaceHop row still exists in %s - the "
            "classification must go through the derivation action" % msi.msi_file
        )
        for action, row in ca_table.rows.items():
            assert not (row[0] == "51" and row[1] == "VIO_INPLACE_HOP"), (
                "custom action '%s' is a type-51 assignment of "
                "VIO_INPLACE_HOP - the verdict must be derived "
                "(CA_DeriveInPlaceHop), not assigned" % action
            )


def test_inplace_hop_sequence_row(get_msis):
    """
    The hop classifier must run AFTER AppSearch resolves the old
    product's marker (AppSearch reads it while the related product is
    still installed, so its feature states are still queryable for the
    in-CA MsiQueryFeatureState half of the derivation;
    FindRelatedProducts, earlier still, sets
    WIX_UPGRADE_DETECTED for the condition) and BEFORE the actions whose
    conditions read the verdict - RemoveExistingProducts at one end and
    ProcessDriverPackages at the other. The condition is pinned verbatim:
    it is the definition of "this removal is an in-place hop".
    """
    expected_condition = "VIO_INPLACE_CAPABLE AND WIX_UPGRADE_DETECTED"
    for msi in get_msis:
        seq = msi.get_table("InstallExecuteSequence")
        ca_row = seq.get_row("CA_DeriveInPlaceHop")
        assert expected_condition in ca_row, (
            "CA_DeriveInPlaceHop condition is not the verbatim marker + "
            "upgrade gate: %s" % ca_row
        )
        ca_seq = int(ca_row[-1])
        appsearch_seq = int(seq.get_row("AppSearch")[-1])
        frp_seq = int(seq.get_row("FindRelatedProducts")[-1])
        rep_seq = int(seq.get_row("RemoveExistingProducts")[-1])
        pdp_seq = int(seq.get_row("ProcessDriverPackages")[-1])
        assert frp_seq < ca_seq, (
            "CA_DeriveInPlaceHop runs before FindRelatedProducts: "
            "WIX_UPGRADE_DETECTED cannot be set yet, and the condition "
            "would never fire"
        )
        assert appsearch_seq < ca_seq, (
            "CA_DeriveInPlaceHop runs before AppSearch: the marker cannot "
            "be resolved yet"
        )
        assert ca_seq < rep_seq, (
            "CA_DeriveInPlaceHop runs after RemoveExistingProducts: the "
            "old product (and with it the queryable feature states) may "
            "already be gone"
        )
        assert ca_seq < pdp_seq, (
            "CA_DeriveInPlaceHop runs after ProcessDriverPackages: the "
            "keep-devices decision cannot read the verdict"
        )


def test_upgrade_table_shape(get_msis):
    """
    The hop classification no longer authorizes an Upgrade-table row: the
    table carries exactly WiX's MajorUpgrade pair (the removable-product
    detection row and the downgrade row), and VIO_INPLACE_HOP - never an
    Upgrade-table property in this design - must not appear. A reverted
    marker mechanism would resurface as a third row here.
    """
    expected_action_properties = {"WIX_UPGRADE_DETECTED", "WIX_DOWNGRADE_DETECTED"}
    for msi in get_msis:
        rows = _get_raw_table_rows(msi, "Upgrade")
        action_properties = {row[-1] for row in rows}
        assert "VIO_INPLACE_HOP" not in action_properties, (
            "VIO_INPLACE_HOP is set from an Upgrade-table row again - the "
            "version-range mechanism has deviated from the marker design"
        )
        assert action_properties == expected_action_properties, (
            "unexpected Upgrade-table rows: %s" % sorted(action_properties)
        )
        assert len(rows) == 2, (
            "expected exactly the two MajorUpgrade rows, found %d" % len(rows)
        )
# The configuration-hook sequence: the capture (CA_ConfigHookCapture) is an
# IMMEDIATE custom action deliberately sequenced between InstallInitialize
# and RemoveExistingProducts - the pre-churn capture slot.  MSI error 2613
# makes an in-script (deferred/rollback/commit) custom action in that
# window fatal on real upgrades (fresh installs hide it, because
# RemoveExistingProducts no-ops there), so the window must stay free of
# in-script actions.  msidbCustomActionTypeInScript = 0x400.
CUSTOMACTION_TYPE_IN_SCRIPT = 0x400

# The canonical configuration backup, spelled identically in the Type-51
# arm rows (properties.wxs) and in the immediate capture (ConfigHook.cpp,
# CONFIG_HOOK_BACKUP_RELPATH, resolved from CommonAppDataFolder).  The
# deferred restore receives its path pre-expanded through
# CustomActionData, the capture composes it from the live session - the
# test pins the two spellings to each other.
CONFIG_HOOK_BACKUP_FILE = "Virtio-Win\\netconfig-backup.json"

CONFIG_HOOK_CAPTURE_CONDITION = (
    "WIX_UPGRADE_DETECTED AND NOT VIO_INPLACE_HOP AND NOT VIO_CONFIG_HOOK_DISABLE"
)
# The restore is scheduled on genuine upgrades and on explicit
# VIO_CONFIG_HOOK_CONSUME requests only: a default fresh install never
# runs it, so nothing pre-existing is ever consumed implicitly.
CONFIG_HOOK_RESTORE_CONDITION = (
    "(WIX_UPGRADE_DETECTED OR VIO_CONFIG_HOOK_CONSUME) "
    "AND NOT VIO_INPLACE_HOP AND NOT VIO_CONFIG_HOOK_DISABLE"
)
# The four-field shape of the Type-51 arm rows' CustomActionData:
# <backup path>|<override slot>|<armed slot>|<consume slot>.  The armed
# slot is filled at runtime by the capture CA (VIO_CONFIG_HOOK_ARMED);
# an unset armed slot means "not armed" and the restore consumes nothing
# without an explicit consume request.
CONFIG_HOOK_ARM_ROW_VALUES = (
    "[CommonAppDataFolder]"
    + CONFIG_HOOK_BACKUP_FILE
    + "|[VIO_CONFIG_HOOK_RESTORE]|[VIO_CONFIG_HOOK_ARMED]|[VIO_CONFIG_HOOK_CONSUME]"
)


def test_no_in_script_custom_action_before_remove_existing_products(get_msis):
    """
    The 2613 invariant: no in-script (deferred/rollback/commit) custom
    action may be sequenced between InstallInitialize and
    RemoveExistingProducts (InstallExecuteSequence table), or every real
    upgrade dies with error 2613.  The pre-REP window in this package holds
    exactly CA_ConfigHookCapture - and the capture must stay IMMEDIATE.
    """
    for msi in get_msis:
        seq = msi.get_table("InstallExecuteSequence")
        ca = msi.get_table("CustomAction")
        install_initialize = int(seq.get_row("InstallInitialize")[1])
        remove_existing = int(seq.get_row("RemoveExistingProducts")[1])
        window = [
            action
            for action, row in seq.rows.items()
            if action in ca.rows
            and install_initialize < int(row[1]) < remove_existing
        ]
        for action in window:
            assert int(ca.get_row(action)[0]) & CUSTOMACTION_TYPE_IN_SCRIPT == 0, (
                "%s: custom action %s is in-script inside the "
                "InstallInitialize..RemoveExistingProducts window "
                "(MSI error 2613)" % (msi.get_arch(), action)
            )
        assert "CA_ConfigHookCapture" in window, (
            "%s: the configuration capture is not sequenced before "
            "RemoveExistingProducts - the pre-churn capture slot is "
            "empty" % msi.get_arch()
        )


def test_config_hook_custom_actions(get_msis):
    """
    The configuration-hook custom action rows: entry points against the
    CA DLL, the execution context of each action (immediate capture,
    SYSTEM-elevated deferred restore with the best-effort Continue flag,
    SYSTEM-elevated rollback twin), and the Type-51 arm rows that compose
    the deferred CustomActionData - both must aim the deferred actions at
    the same canonical backup file the immediate capture writes.
    """
    for msi in get_msis:
        ca = msi.get_table("CustomAction")
        for action, entry in (
            ("CA_ConfigHookCapture", "ConfigHookCapture"),
            ("CA_ConfigHookRestore", "ConfigHookRestore"),
            ("CA_ConfigHookRollbackRestore", "ConfigHookRollbackRestore"),
            ("CA_ConfigHookRollbackRestoreLate", "ConfigHookRollbackRestore"),
        ):
            row = ca.get_row(action)
            assert row[2] == entry, (
                "%s: %s does not point at DllEntry %s" % (msi.get_arch(), action, entry)
            )
        # the capture is immediate (its Return policy is the build-time
        # ConfigHookPolicy knob and may flip the Continue bit - only the
        # in-script bit is invariant here)
        assert int(ca.get_row("CA_ConfigHookCapture")[0]) & CUSTOMACTION_TYPE_IN_SCRIPT == 0, (
            "%s: the configuration capture must be an immediate action" % msi.get_arch()
        )
        # the deferred restore: InScript + NoImpersonate (SYSTEM) + Continue
        restore_type = int(ca.get_row("CA_ConfigHookRestore")[0])
        assert restore_type & CUSTOMACTION_TYPE_IN_SCRIPT, (
            "%s: the configuration restore must be deferred" % msi.get_arch()
        )
        assert restore_type & 0x800, (
            "%s: the configuration restore must run as SYSTEM" % msi.get_arch()
        )
        assert restore_type & 0x40, (
            "%s: the configuration restore must be best-effort (Continue)" % msi.get_arch()
        )
        # the rollback twin: InScript + NoImpersonate + Rollback
        rollback_type = int(ca.get_row("CA_ConfigHookRollbackRestore")[0])
        assert rollback_type & CUSTOMACTION_TYPE_IN_SCRIPT, (
            "%s: the rollback restore twin must be an in-script action" % msi.get_arch()
        )
        assert rollback_type & 0x800, (
            "%s: the rollback restore twin must run as SYSTEM" % msi.get_arch()
        )
        assert rollback_type & 0x100, (
            "%s: the rollback restore twin must carry the rollback flag" % msi.get_arch()
        )
        # the LATE rollback twin: the same entry point, same execution
        # context - the second idempotent pass that runs near the end of
        # the rollback playback
        rollback_late_type = int(ca.get_row("CA_ConfigHookRollbackRestoreLate")[0])
        assert rollback_late_type & CUSTOMACTION_TYPE_IN_SCRIPT, (
            "%s: the late rollback restore twin must be an in-script action" % msi.get_arch()
        )
        assert rollback_late_type & 0x800, (
            "%s: the late rollback restore twin must run as SYSTEM" % msi.get_arch()
        )
        assert rollback_late_type & 0x100, (
            "%s: the late rollback restore twin must carry the rollback flag" % msi.get_arch()
        )
        # the Type-51 arm rows: CustomActionData = backup path + the
        # override-script slot + the armed slot + the consume slot,
        # '|'-separated, aimed at the deferred pair and both twins
        for arm, deferred in (
            ("CA_SetVioConfigHookArms", "CA_ConfigHookRestore"),
            ("CA_SetVioConfigHookRollbackArms", "CA_ConfigHookRollbackRestore"),
            ("CA_SetVioConfigHookRollbackArmsLate", "CA_ConfigHookRollbackRestoreLate"),
        ):
            row = ca.get_row(arm)
            assert int(row[0]) == 51, (
                "%s: %s must be a Type-51 property-set row" % (msi.get_arch(), arm)
            )
            assert row[1] == deferred, (
                "%s: %s must set the CustomActionData of %s" % (msi.get_arch(), arm, deferred)
            )
            assert row[2] == CONFIG_HOOK_ARM_ROW_VALUES, (
                "%s: %s must arm %s with the canonical backup file (%s), "
                "the VIO_CONFIG_HOOK_RESTORE override slot, the capture's "
                "VIO_CONFIG_HOOK_ARMED slot and the VIO_CONFIG_HOOK_CONSUME "
                "slot, '|'-separated"
                % (msi.get_arch(), arm, deferred, CONFIG_HOOK_BACKUP_FILE)
            )


def test_config_hook_sequence(get_msis):
    """
    The configuration-hook InstallExecuteSequence rows and their gating
    conditions: the capture runs on the upgrade-driven field hop only
    (WIX_UPGRADE_DETECTED AND NOT VIO_INPLACE_HOP), inside the pre-REP
    window; the restore and its rollback twins run on genuine upgrade
    sessions and explicit VIO_CONFIG_HOOK_CONSUME requests only
    ((WIX_UPGRADE_DETECTED OR VIO_CONFIG_HOOK_CONSUME) AND NOT
    VIO_INPLACE_HOP) - a default fresh install never schedules them, so
    nothing pre-existing is consumed implicitly; VIO_CONFIG_HOOK_DISABLE
    silences all three; each Type-51 arm row precedes the action it arms.
    """
    for msi in get_msis:
        seq = msi.get_table("InstallExecuteSequence")
        capture = seq.get_row("CA_ConfigHookCapture")
        assert capture[0] == CONFIG_HOOK_CAPTURE_CONDITION, (
            "%s: the capture condition changed: %s" % (msi.get_arch(), capture[0])
        )
        install_initialize = int(seq.get_row("InstallInitialize")[1])
        remove_existing = int(seq.get_row("RemoveExistingProducts")[1])
        assert install_initialize < int(capture[1]) < remove_existing, (
            "%s: the capture is not inside the pre-RemoveExistingProducts "
            "window" % msi.get_arch()
        )
        restore = seq.get_row("CA_ConfigHookRestore")
        assert restore[0] == CONFIG_HOOK_RESTORE_CONDITION, (
            "%s: the restore condition changed: %s" % (msi.get_arch(), restore[0])
        )
        assert int(restore[1]) < int(seq.get_row("InstallFinalize")[1]), (
            "%s: the restore must precede InstallFinalize" % msi.get_arch()
        )
        rollback = seq.get_row("CA_ConfigHookRollbackRestore")
        assert rollback[0] == CONFIG_HOOK_RESTORE_CONDITION, (
            "%s: the rollback twin condition changed: %s" % (msi.get_arch(), rollback[0])
        )
        assert int(rollback[1]) > int(seq.get_row("RemoveFiles")[1]), (
            "%s: the rollback twin must run after RemoveFiles (the "
            "legacy restore pair's twin slot)" % msi.get_arch()
        )
        assert int(seq.get_row("CA_SetVioConfigHookArms")[1]) < int(restore[1]), (
            "%s: the arm row must precede the restore it arms" % msi.get_arch()
        )
        assert int(seq.get_row("CA_SetVioConfigHookRollbackArms")[1]) < int(rollback[1]), (
            "%s: the rollback arm row must precede the twin it arms" % msi.get_arch()
        )
        # The LATE rollback twin: the second idempotent re-apply pass,
        # scheduled right AFTER RemoveExistingProducts - the deepest
        # legal playback position that stays OUTSIDE the 2613 window
        # (an in-script action between InstallInitialize and
        # RemoveExistingProducts is fatal on real upgrades) - so its
        # arm row (immediate, the capture has run at that point) still
        # sees the armed verdict, and in the backward playback it runs
        # after everything scripted later has unwound.
        rollback_late = seq.get_row("CA_ConfigHookRollbackRestoreLate")
        assert rollback_late[0] == CONFIG_HOOK_RESTORE_CONDITION, (
            "%s: the late rollback twin condition changed: %s" % (msi.get_arch(), rollback_late[0])
        )
        assert int(remove_existing) < int(rollback_late[1]), (
            "%s: the late rollback twin must be scheduled after "
            "RemoveExistingProducts (an earlier position would sit it "
            "inside the fatal pre-REP in-script window)" % msi.get_arch()
        )
        assert int(rollback_late[1]) < int(restore[1]), (
            "%s: the late rollback twin must be scheduled before the "
            "deferred restore, so the backward rollback playback reaches "
            "it LAST (it re-applies after the restore's own position has "
            "long unwound)" % msi.get_arch()
        )
        assert int(seq.get_row("CA_SetVioConfigHookRollbackArmsLate")[1]) < int(rollback_late[1]), (
            "%s: the late rollback arm row must precede the twin it arms" % msi.get_arch()
        )
        assert int(seq.get_row("CA_SetVioConfigHookRollbackArmsLate")[1]) > int(remove_existing), (
            "%s: the late rollback arm row runs after RemoveExistingProducts, "
            "so the capture's armed verdict (set before REP) is settled "
            "when the data is composed" % msi.get_arch()
        )

