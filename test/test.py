import os
import subprocess
import pytest
import msi_values

MSIx64_PATH = "../tmp/virtio-win-drivers-installer/virtio-win-gt-x64.msi"
MSIx86_PATH = "../tmp/virtio-win-drivers-installer/virtio-win-gt-x86.msi"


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
    return [MSI(MSIx64_PATH, "x64"), MSI(MSIx86_PATH, "x86")]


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
        "x64": ["2", r"SOFTWARE\RedHat\Virtio-Win", "NetInPlaceCapable", "18"],
        "x86": ["2", r"SOFTWARE\RedHat\Virtio-Win", "NetInPlaceCapable", "2"],
    }
    for msi in get_msis:
        row = msi.get_table("RegLocator").get_row("NetInPlaceCapableSearch")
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


def test_netkvm_feature_carries_marker(get_msis):
    """
    The marker component lives under the NetKVM feature: marker
    existence means 'a capable build INSTALLED NETKVM', so a product
    whose NetKVM feature was never installed must leave no marker and
    never classify as an in-place hop. A move to another feature (or a
    feature-less component group) silently changes that meaning.
    """
    for msi in get_msis:
        rows = [tuple(r) for r in _get_raw_table_rows(msi, "FeatureComponents")]
        assert ("FE_network_driver", "CMP_netkvm_inplace_capability") in rows, (
            "the in-place capability marker component is not a member of "
            "the NetKVM feature (FE_network_driver): %s" % msi.msi_file
        )


def test_inplace_hop_custom_action_row(get_msis):
    """
    CA_SetVioInPlaceHop is the type-51 property assignment that turns the
    marker search result into the VIO_INPLACE_HOP verdict. WiX compiles
    Property/Value custom actions to Source=property, Target=value (the
    CA_ScheduleReboot shape); any other Source/Target means the action
    sets something else than the hop property.
    """
    _, expected_values = msi_values.get_expected_inplace_hop_custom_action()
    _generic_msi_value_test(get_msis, "CustomAction", expected_values)


def test_inplace_hop_sequence_row(get_msis):
    """
    The hop classifier must run AFTER AppSearch resolves the old
    product's marker (AppSearch reads it while the related product is
    still installed; FindRelatedProducts, earlier still, sets
    WIX_UPGRADE_DETECTED for the condition) and BEFORE the actions whose
    conditions read the verdict - RemoveExistingProducts at one end and
    ProcessDriverPackages at the other. The condition is pinned verbatim:
    it is the definition of "this removal is an in-place hop".
    """
    expected_condition = "VIO_INPLACE_CAPABLE AND WIX_UPGRADE_DETECTED"
    for msi in get_msis:
        seq = msi.get_table("InstallExecuteSequence")
        ca_row = seq.get_row("CA_SetVioInPlaceHop")
        assert expected_condition in ca_row, (
            "CA_SetVioInPlaceHop condition is not the verbatim marker + "
            "upgrade gate: %s" % ca_row
        )
        ca_seq = int(ca_row[-1])
        appsearch_seq = int(seq.get_row("AppSearch")[-1])
        frp_seq = int(seq.get_row("FindRelatedProducts")[-1])
        rep_seq = int(seq.get_row("RemoveExistingProducts")[-1])
        pdp_seq = int(seq.get_row("ProcessDriverPackages")[-1])
        assert frp_seq < ca_seq, (
            "CA_SetVioInPlaceHop runs before FindRelatedProducts: "
            "WIX_UPGRADE_DETECTED cannot be set yet, and the condition "
            "would never fire"
        )
        assert appsearch_seq < ca_seq, (
            "CA_SetVioInPlaceHop runs before AppSearch: the marker cannot "
            "be resolved yet"
        )
        assert ca_seq < rep_seq, (
            "CA_SetVioInPlaceHop runs after RemoveExistingProducts: the "
            "old product (and its marker) may already be gone"
        )
        assert ca_seq < pdp_seq, (
            "CA_SetVioInPlaceHop runs after ProcessDriverPackages: the "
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

