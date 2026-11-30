"""Generate Swing setup code for the three upstream GridBagLayout designer forms."""
import json
from pathlib import Path
import xml.etree.ElementTree as ET

ANCHORS = {0: "CENTER", 1: "NORTH", 2: "SOUTH", 4: "EAST", 8: "WEST", 5: "NORTHEAST",
           6: "SOUTHEAST", 9: "NORTHWEST", 10: "SOUTHWEST"}


def compile_form(form, dest, bundle="com/uprfvx/random/gui/Bundle"):
    root = ET.parse(form).getroot()
    for node in root.iter():
        node.tag = node.tag.split("}")[-1]
    statements = []
    names = {}
    emit = statements.append

    def string(node, key="key", value="value"):
        if key in node.attrib:
            return f'resources.getString({json.dumps(node.attrib[key])})'
        return json.dumps(node.get(value, ""))

    def build(node):
        var = "c" + node.attrib["id"]
        names[node.attrib["id"]] = var
        if node.tag == "nested-form":
            kind = Path(node.attrib["form-file"]).stem
            emit(f'this.{node.attrib["binding"]} = new {kind}();')
            return "this." + node.attrib["binding"] + ".form"
        kind = node.get("class") or {"grid": "javax.swing.JPanel", "tabbedpane": "javax.swing.JTabbedPane",
                                     "hspacer": "javax.swing.JPanel", "vspacer": "javax.swing.JPanel", "scrollpane": "javax.swing.JScrollPane"}[node.tag]
        emit(f'{kind} {var} = new {kind}();')
        if node.get("binding"):
            emit(f'{var}.setName({json.dumps(node.get("binding"))});')
            emit(f'this.{node.get("binding")} = {var};')
        if node.tag == "grid":
            emit(f'{var}.setLayout(new java.awt.GridBagLayout());')
        if node.tag in ("vspacer", "hspacer"):
            emit(f'{var}.setOpaque(false);')
        for prop in node.findall("properties/*"):
            name = prop.tag
            argument = prop.get("value")
            if name in ("text", "toolTipText", "label", "name"):
                argument = string(prop)
            elif name in ("preferredSize", "maximumSize", "minimumSize"):
                argument = f'new java.awt.Dimension({prop.get("width")}, {prop.get("height")})'
            elif name == "background":
                argument = f'new java.awt.Color({prop.attrib.get("color", "0")})'
            elif name == "font":
                argument = f'{var}.getFont().deriveFont({prop.get("style","0")})'
            elif name == "icon":
                argument = f'new javax.swing.ImageIcon(getClass().getResource({json.dumps("/" + argument)}))'
            elif name == "model":
                items = ", ".join(string(item) for item in prop)
                argument = f'new javax.swing.DefaultComboBoxModel(new String[]{{{items}}})'
            elif name == "labelFor" and not argument:
                continue
            elif name == "margin":
                argument = 'new java.awt.Insets(%s)' % ', '.join(prop.get(k) for k in ('top','left','bottom','right'))
            elif name == "alignmentY":
                argument += "f"
            emit(f'{var}.set{name[0].upper() + name[1:]}({argument});')
        border = node.find("border")
        if border is not None and (border.get("title-key") or border.get("title")):
            emit(f'{var}.setBorder(javax.swing.BorderFactory.createTitledBorder({string(border, "title-key", "title")}));')
        for child in node.findall("children/*"):
            item = build(child)
            tab = child.find("constraints/tabbedpane")
            if tab is not None:
                emit(f'{var}.addTab({string(tab, "title-key", "title")}, {item});')
                continue
            if node.tag == "scrollpane":
                emit(f'{var}.setViewportView({item});')
                continue
            if child.find("constraints/grid") is None:
                emit(f'{var}.add({item});')
                continue
            grid = child.find("constraints/grid").attrib
            bag_node = child.find("constraints/gridbag")
            bag = bag_node.attrib if bag_node is not None else {}
            anchor = ANCHORS[int(grid["anchor"])]
            fill = ("NONE", "HORIZONTAL", "VERTICAL", "BOTH")[int(grid["fill"])]
            insets = ", ".join(bag.get(k, "0") for k in ("top","left","bottom","right"))
            emit(f'{var}.add({item}, new java.awt.GridBagConstraints({grid["column"]}, {grid["row"]}, '
                 f'{grid["col-span"]}, {grid["row-span"]}, {bag.get("weightx",0)}, {bag.get("weighty",0)}, '
                 f'java.awt.GridBagConstraints.{anchor}, java.awt.GridBagConstraints.{fill}, '
                 f'new java.awt.Insets({insets}), {bag.get("ipadx",0)}, {bag.get("ipady",0)}));')
        return var

    build(root.find("grid"))
    for group in root.findall("buttonGroups/group"):
        var = group.attrib["name"]
        emit(f'javax.swing.ButtonGroup {var} = new javax.swing.ButtonGroup();')
        for member in group:
            if member.attrib["id"] in names:  # The upstream designer file retains deleted member IDs.
                emit(f'{var}.add({names[member.attrib["id"]]});')
    source = form.with_suffix(".java").read_text(encoding="utf-8")
    setup = ('\n{\njava.util.ResourceBundle resources = java.util.ResourceBundle.getBundle('
             f'"{bundle}");\n' + "\n".join(statements) + '\n}\n')
    dest.parent.mkdir(parents=True, exist_ok=True)
    dest.write_text(source[:source.rindex("}")] + setup + "}\n", encoding="utf-8")
