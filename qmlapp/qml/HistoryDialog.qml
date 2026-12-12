import QtQuick
import QtQuick.Controls
import QtQuick.Layouts

Dialog {
    id: root
    title: qsTr("扫描历史")
    modal: true
    width: 980
    height: 680
    anchors.centerIn: Overlay.overlay
    standardButtons: Dialog.NoButton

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
            Label {
                text: qsTr("数据库占用：%1 · %2 份快照")
                          .arg(historyService.storageSizeText)
                          .arg(historyService.snapshots.length)
                color: theme.textMuted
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
            Layout.fillHeight: true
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
                    color: rowMouse.hovered ? theme.controlHover : theme.surface
                    border.color: "transparent"
                    radius: 3
                    HoverHandler { id: rowMouse }
                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: 8
                        anchors.rightMargin: 8
                        spacing: 8
                        Label {
                            Layout.fillWidth: true
                            text: modelData.root + "  ·  " + modelData.scannedAtText
                                  + "  ·  " + qsTr("扫描数据") + " " + modelData.sizeText
                                  + "  ·  " + qsTr("数据库") + " " + modelData.databaseSizeText
                            color: theme.text
                            elide: Text.ElideMiddle
                        }
                        ToolButton {
                            objectName: "openSnapshotFolder"
                            ToolTip.visible: hovered
                            ToolTip.text: qsTr("打开所在文件夹")
                            contentItem: Glyph { iconName: "folder-open"; size: metrics.small; color: theme.textMuted }
                            onClicked: appHost.revealInExplorer(modelData.path)
                        }
                        ToolButton {
                            enabled: !historyService.compareBusy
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
            Item { Layout.fillWidth: true }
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
