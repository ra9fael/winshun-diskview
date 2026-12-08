import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Dialog {
    id: root
    title: qsTr("扫描历史与对比")
    modal: true
    width: 980
    height: 680
    anchors.centerIn: Overlay.overlay
    standardButtons: Dialog.NoButton

    property string selectedBaseline: historyService.baselinePath
    property string selectedCurrent: historyService.currentPath

    onOpened: historyService.refresh()

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 16
        spacing: 10

        RowLayout {
            Layout.fillWidth: true
            Label {
                text: qsTr("快照历史")
                color: theme.text
                font.weight: Font.DemiBold
                font.pixelSize: metrics.caption
            }
            Item { Layout.fillWidth: true }
            ThemedButton {
                iconName: "arrow-clockwise"
                text: qsTr("刷新")
                onClicked: historyService.refresh()
            }
        }

        Rectangle {
            Layout.fillWidth: true
            Layout.preferredHeight: 170
            color: theme.surface
            border.color: theme.border
            radius: 4

            ListView {
                id: snapshotList
                anchors.fill: parent
                anchors.margins: 6
                clip: true
                spacing: 2
                model: historyService.snapshots
                delegate: Rectangle {
                    required property var modelData
                    width: snapshotList.width
                    height: 42
                    color: modelData.path === root.selectedCurrent ? theme.controlHover : theme.surface
                    border.color: modelData.path === root.selectedBaseline ? theme.accent : "transparent"
                    radius: 3
                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: 8
                        anchors.rightMargin: 8
                        spacing: 8
                        Label {
                            Layout.fillWidth: true
                            text: modelData.root + "  ·  " + modelData.scannedAtText
                                  + "  ·  " + modelData.sizeText
                            color: theme.text
                            elide: Text.ElideMiddle
                        }
                        ThemedButton {
                            compactHeight: 28
                            text: root.selectedBaseline === modelData.path ? qsTr("基准") : qsTr("设为基准")
                            onClicked: {
                                root.selectedBaseline = modelData.path
                                historyService.setBaseline(modelData.path)
                            }
                        }
                        ThemedButton {
                            compactHeight: 28
                            text: root.selectedCurrent === modelData.path ? qsTr("当前") : qsTr("设为当前")
                            onClicked: {
                                root.selectedCurrent = modelData.path
                                historyService.setCurrent(modelData.path)
                            }
                        }
                        ToolButton {
                            ToolTip.visible: hovered
                            ToolTip.text: qsTr("删除快照")
                            contentItem: Glyph { iconName: "trash"; size: metrics.small; color: theme.error }
                            onClicked: historyService.removeSnapshot(modelData.path)
                        }
                    }
                }
            }
            Label {
                anchors.centerIn: parent
                visible: historyService.snapshots.length === 0 && historyService.errorText.length === 0
                text: qsTr("还没有扫描快照")
                color: theme.textMuted
            }
        }

        RowLayout {
            Layout.fillWidth: true
            TextField {
                id: searchField
                Layout.fillWidth: true
                placeholderText: qsTr("搜索变化项")
                enabled: historyService.baselinePath.length > 0 && historyService.currentPath.length > 0
            }
            ThemedButton {
                iconName: "git-diff"
                text: qsTr("比较")
                enabled: historyService.baselinePath.length > 0
                         && historyService.currentPath.length > 0
                onClicked: historyService.compare(searchField.text)
            }
        }

        Rectangle {
            Layout.fillWidth: true
            Layout.fillHeight: true
            color: theme.surface
            border.color: theme.border
            radius: 4

            ListView {
                id: diffList
                anchors.fill: parent
                anchors.margins: 6
                clip: true
                spacing: 2
                model: historyService.diffRows
                delegate: RowLayout {
                    required property var modelData
                    width: diffList.width
                    height: 34
                    spacing: 8
                    Label {
                        Layout.fillWidth: true
                        text: modelData.path
                        color: theme.text
                        elide: Text.ElideMiddle
                    }
                    Label {
                        Layout.preferredWidth: 90
                        text: modelData.kind
                        color: modelData.kind === "grew" ? theme.warn
                             : modelData.kind === "added" ? theme.accent
                             : modelData.kind === "removed" ? theme.error : theme.textMuted
                    }
                    Label {
                        Layout.preferredWidth: 110
                        text: modelData.delta > 0 ? "+" + modelData.delta : modelData.delta
                        color: theme.textMuted
                    }
                    ThemedButton {
                        compactHeight: 28
                        text: qsTr("加入待删除")
                        enabled: modelData.kind === "added" || modelData.kind === "grew" || modelData.kind === "shrank"
                        onClicked: historyService.addPendingDelete(modelData.deletePath,
                                                                    modelData.isDirectory,
                                                                    Math.max(modelData.oldSize, modelData.newSize))
                    }
                }
            }
            Label {
                anchors.centerIn: parent
                visible: historyService.diffRows.length === 0
                text: qsTr("选择两次扫描后开始比较")
                color: theme.textMuted
            }
        }

        RowLayout {
            Layout.fillWidth: true
            Label {
                text: qsTr("待删除：%1 项 · %2").arg(historyService.pendingDeletes.length)
                      .arg(historyService.pendingBytes)
                color: historyService.pendingDeletes.length > 0 ? theme.warn : theme.textMuted
            }
            Item { Layout.fillWidth: true }
            ThemedButton {
                text: qsTr("执行待删除")
                enabled: historyService.pendingDeletes.length > 0
                onClicked: historyService.executePendingDeletes()
            }
            ThemedButton { text: qsTr("关闭"); onClicked: root.close() }
        }

        Label {
            Layout.fillWidth: true
            visible: historyService.errorText.length > 0
            text: historyService.errorText
            color: theme.error
            wrapMode: Text.WordWrap
        }
    }
}
