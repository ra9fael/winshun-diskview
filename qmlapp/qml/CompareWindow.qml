import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import QtQuick.Window

Window {
    id: root
    title: qsTr("快照对比")
    width: 1120
    height: 760
    minimumWidth: 820
    minimumHeight: 560
    color: theme.window
    modality: Qt.NonModal

    property string filterText: ""
    property string currentDirectory: ""
    property string selectedBaseline: ""
    property string selectedCurrent: ""
    property int selectedRow: -1
    property string treeBaseline: ""
    property string treeCurrent: ""
    property string pendingTreePath: ""
    property var treeCache: ({})
    property double minimumDeltaBytes: 0
    property double maximumDeltaBytes: -1
    property string nameMatchPattern: ""
    property string nameExcludePattern: ""
    property string filterError: ""

    ListModel { id: treeRows }

    function snapshotsForRoot(rootPath) {
        return historyService.snapshots.filter(snapshot => snapshot.volume === rootPath)
    }

    function startComparison() {
        applyFilters()
    }

    function appendTreeRows(rows, parentPath, insertAt, totalCount) {
        const visibleRows = treeCache[parentPath] || []
        let insertion = insertAt
        for (const row of rows) {
            const item = {
                path: row.path,
                name: row.name,
                isDirectory: row.isDirectory,
                hasChildren: row.hasChildren,
                expanded: false,
                childrenLoaded: false,
                depth: parentPath.length ? parentPath.split("/").length : 0,
                kind: row.kind,
                kindText: row.kindText,
                oldSizeText: row.oldSizeText,
                newSizeText: row.newSizeText,
                delta: row.delta,
                deltaDisplayText: row.deltaDisplayText,
                isMore: false,
                loadParent: ""
            }
            if (insertion < 0) treeRows.append(item)
            else treeRows.insert(insertion++, item)
            visibleRows.push(item)
        }
        if (visibleRows.length < totalCount) {
            const moreRow = {
                path: parentPath.length ? parentPath + "/.__load_more__" : ".__load_more__",
                name: qsTr("加载更多…"),
                isDirectory: false,
                hasChildren: false,
                expanded: false,
                childrenLoaded: true,
                depth: parentPath.length ? parentPath.split("/").length : 0,
                kind: "more",
                kindText: "",
                oldSizeText: "",
                newSizeText: "",
                delta: 0,
                deltaDisplayText: "",
                isMore: true,
                loadParent: parentPath
            }
            if (insertion < 0) treeRows.append(moreRow)
            else treeRows.insert(insertion, moreRow)
            visibleRows.push(moreRow)
        }
        treeCache[parentPath] = visibleRows
    }

    function insertCachedChildren(rowIndex, parentPath) {
        const children = treeCache[parentPath] || []
        let insertAt = rowIndex + 1
        for (const child of children) {
            treeRows.insert(insertAt++, child)
            if (child.expanded) {
                insertAt = insertCachedChildren(insertAt - 1, child.path)
            }
        }
        return insertAt
    }

    function removeVisibleDescendants(rowIndex, parentPath) {
        let removeCount = 0
        for (let index = rowIndex + 1; index < treeRows.count; ++index) {
            if (!treeRows.get(index).path.startsWith(parentPath + "/")) break
            ++removeCount
        }
        if (removeCount) treeRows.remove(rowIndex + 1, removeCount)
    }

    function updateCachedRow(path, propertyName, value) {
        for (const parentPath in treeCache) {
            const rows = treeCache[parentPath]
            const row = rows.find(item => item.path === path)
            if (row) row[propertyName] = value
        }
    }

    function toggleTreeRow(rowIndex, path, hasChildren, expanded, childrenLoaded) {
        if (!hasChildren) return
        if (expanded) {
            treeRows.setProperty(rowIndex, "expanded", false)
            updateCachedRow(path, "expanded", false)
            removeVisibleDescendants(rowIndex, path)
            return
        }
        treeRows.setProperty(rowIndex, "expanded", true)
        updateCachedRow(path, "expanded", true)
        if (childrenLoaded) {
            insertCachedChildren(rowIndex, path)
            return
        }
        if (historyService.compareBusy) {
            treeRows.setProperty(rowIndex, "expanded", false)
            return
        }
        pendingTreePath = path
        runComparison(filterText, path, 0)
    }

    function runComparison(text, directory, page) {
        if (!selectedBaseline.length || !selectedCurrent.length || selectedBaseline === selectedCurrent)
            return
        if (treeBaseline !== selectedBaseline || treeCurrent !== selectedCurrent) {
            treeRows.clear()
            treeCache = ({})
            treeBaseline = selectedBaseline
            treeCurrent = selectedCurrent
            directory = ""
        }
        if (pendingTreePath.length && pendingTreePath !== directory)
            pendingTreePath = ""
        historyService.setBaseline(selectedBaseline)
        historyService.setCurrent(selectedCurrent)
        currentDirectory = directory
        selectedRow = -1
        filterText = text
        historyService.compare(text, directory, page, minimumDeltaBytes, maximumDeltaBytes,
                               nameMatchPattern, nameExcludePattern)
    }

    function applyFilters() {
        try {
            new RegExp(matchNameField.text)
            new RegExp(excludeNameField.text)
        } catch (error) {
            filterError = qsTr("名称正则表达式无效")
            return
        }
        const minimumMb = minimumSizeField.text.trim() ? Number(minimumSizeField.text) : 0
        const maximumMb = maximumSizeField.text.trim() ? Number(maximumSizeField.text) : -1
        if (!Number.isFinite(minimumMb) || !Number.isFinite(maximumMb)
            || minimumMb < 0 || (maximumMb >= 0 && maximumMb < minimumMb)) {
            filterError = qsTr("大小范围无效，最大值必须不小于最小值")
            return
        }
        filterError = ""
        filterText = filterField.text
        minimumDeltaBytes = minimumMb * 1024 * 1024
        maximumDeltaBytes = maximumMb < 0 ? -1 : maximumMb * 1024 * 1024
        nameMatchPattern = matchNameField.text
        nameExcludePattern = excludeNameField.text
        treeRows.clear()
        treeCache = ({})
        pendingTreePath = ""
        runComparison(filterField.text, "", 0)
    }

    Connections {
        target: historyService
        function onDiffChanged() {
            if (historyService.compareBusy || root.pendingTreePath !== historyService.diffDirectory)
                return
            const parentPath = root.pendingTreePath
            let parentIndex = -1
            for (let index = 0; index < treeRows.count; ++index) {
                if (treeRows.get(index).path === parentPath) {
                    parentIndex = index
                    break
                }
            }
            let insertAt = parentIndex >= 0 ? parentIndex + 1 : -1
            if (historyService.diffPage > 0) {
                const cachedRows = root.treeCache[parentPath] || []
                const moreIndex = cachedRows.findIndex(row => row.isMore)
                if (moreIndex >= 0) {
                    for (let index = Math.max(0, insertAt); index < treeRows.count; ++index) {
                        if (treeRows.get(index).isMore && treeRows.get(index).loadParent === parentPath) {
                            insertAt = index
                            treeRows.remove(index)
                            break
                        }
                    }
                    cachedRows.splice(moreIndex, 1)
                    root.treeCache[parentPath] = cachedRows
                }
                if (insertAt < 0 && parentIndex >= 0)
                    insertAt = parentIndex + 1 + cachedRows.length
            }
            root.appendTreeRows(historyService.diffRows, parentPath, insertAt,
                                historyService.diffRowCount)
            if (parentIndex >= 0) {
                treeRows.setProperty(parentIndex, "childrenLoaded", true)
                root.updateCachedRow(parentPath, "childrenLoaded", true)
            }
            root.pendingTreePath = ""
            root.expandSingleChangePath()
        }
    }

    function expandSingleChangePath() {
        if (filterText.length || minimumDeltaBytes > 0 || maximumDeltaBytes >= 0
            || nameMatchPattern.length || nameExcludePattern.length) return
        const parentPath = historyService.diffDirectory
        const rows = treeCache[parentPath] || []
        const changedRows = rows.filter(row => !row.isMore && row.kind !== "unchanged")
        let row = null
        if (historyService.diffTotalCount === 1) {
            if (changedRows.length !== 1) return
            row = changedRows[0]
        } else if (historyService.diffTotalCount === 0 && changedRows.length === 0) {
            if (rows.some(item => item.isMore)) return
            const directories = rows.filter(item => !item.isMore && item.isDirectory && item.hasChildren)
            if (directories.length !== 1) return
            row = directories[0]
        } else {
            return
        }
        if (!row.isDirectory || !row.hasChildren || row.expanded
            || row.kind === "added" || row.kind === "removed") return

        let visibleIndex = -1
        for (let index = 0; index < treeRows.count; ++index) {
            if (treeRows.get(index).path === row.path) {
                visibleIndex = index
                break
            }
        }
        if (visibleIndex < 0) return
        treeRows.setProperty(visibleIndex, "expanded", true)
        updateCachedRow(row.path, "expanded", true)
        pendingTreePath = row.path
        runComparison(filterText, row.path, 0)
    }

    onVisibleChanged: {
        if (!visible) return
        historyService.refresh()
        if (currentRootBox.count === 0) return
        if (currentRootBox.currentIndex < 0) currentRootBox.currentIndex = 0
        const choices = snapshotsForRoot(currentRootBox.currentValue)
        if (choices.length > 1 && !selectedBaseline.length) {
            selectedBaseline = choices[choices.length - 1].path
            baselineBox.currentIndex = choices.length - 1
        }
        if (choices.length > 0 && !selectedCurrent.length) {
            selectedCurrent = choices[0].path
            currentBox.currentIndex = 0
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: 16
        spacing: 10

        RowLayout {
            Layout.fillWidth: true
            ColumnLayout {
                Layout.fillWidth: true
                spacing: 3
                Label {
                    text: qsTr("快照对比")
                    color: theme.text
                    font.pixelSize: metrics.body + 5
                    font.weight: Font.DemiBold
                }
                Label {
                    Layout.fillWidth: true
                    text: selectedBaseline.length && selectedCurrent.length
                          ? historyService.snapshots.find(snapshot => snapshot.path === selectedBaseline)?.selectorText
                            + "  →  " + historyService.snapshots.find(snapshot => snapshot.path === selectedCurrent)?.selectorText
                          : qsTr("选择同一磁盘的两个快照以查看占用变化")
                    color: theme.textMuted
                    elide: Text.ElideMiddle
                }
            }
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 10
            ComboBox {
                id: baselineBox
                Layout.fillWidth: true
                Layout.preferredWidth: 1
                textRole: "selectorText"
                valueRole: "path"
                model: root.snapshotsForRoot(currentRootBox.currentValue || "")
                displayText: currentIndex >= 0 ? currentText : qsTr("选择基准快照")
                onActivated: {
                    root.selectedBaseline = currentValue
                    root.treeBaseline = ""
                }
            }
            Label { text: qsTr("对比至"); color: theme.textMuted }
            ComboBox {
                id: currentBox
                Layout.fillWidth: true
                Layout.preferredWidth: 1
                textRole: "selectorText"
                valueRole: "path"
                model: root.snapshotsForRoot(currentRootBox.currentValue || "")
                displayText: currentIndex >= 0 ? currentText : qsTr("选择对比快照")
                onActivated: {
                    root.selectedCurrent = currentValue
                    root.treeCurrent = ""
                }
            }
            ComboBox {
                id: currentRootBox
                Layout.preferredWidth: 180
                textRole: "display"
                valueRole: "value"
                model: {
                    const roots = []
                    for (const snapshot of historyService.snapshots) {
                        if (!roots.includes(snapshot.volume)) roots.push(snapshot.volume)
                    }
                    return roots.map(rootPath => ({display: rootPath, value: rootPath}))
                }
                onActivated: {
                    const choices = root.snapshotsForRoot(currentValue)
                    root.selectedBaseline = choices.length > 1 ? choices[choices.length - 1].path : ""
                    root.selectedCurrent = choices.length > 0 ? choices[0].path : ""
                    root.treeBaseline = ""
                    root.treeCurrent = ""
                    baselineBox.currentIndex = choices.length > 1 ? choices.length - 1 : -1
                    currentBox.currentIndex = choices.length > 0 ? 0 : -1
                }
                Component.onCompleted: {
                    if (count > 0) currentIndex = 0
                }
            }
            ThemedButton {
                text: qsTr("开始对比")
                primary: true
                enabled: root.selectedBaseline.length > 0 && root.selectedCurrent.length > 0
                         && root.selectedBaseline !== root.selectedCurrent && !historyService.compareBusy
                onClicked: root.startComparison()
            }
        }

        RowLayout {
            Layout.fillWidth: true
            TextField {
                id: filterField
                Layout.preferredWidth: 240
                placeholderText: qsTr("筛选当前目录")
                text: root.filterText
                onAccepted: root.applyFilters()
            }
            TextField {
                id: minimumSizeField
                Layout.preferredWidth: 118
                placeholderText: qsTr("最小变化 MB")
                validator: DoubleValidator { bottom: 0 }
                onAccepted: root.applyFilters()
            }
            TextField {
                id: maximumSizeField
                Layout.preferredWidth: 118
                placeholderText: qsTr("最大变化 MB")
                validator: DoubleValidator { bottom: 0 }
                onAccepted: root.applyFilters()
            }
        }
        RowLayout {
            Layout.fillWidth: true
            TextField {
                id: matchNameField
                Layout.fillWidth: true
                placeholderText: qsTr("名称匹配正则")
                onAccepted: root.applyFilters()
            }
            TextField {
                id: excludeNameField
                Layout.fillWidth: true
                placeholderText: qsTr("名称排除正则")
                onAccepted: root.applyFilters()
            }
            ThemedButton {
                text: qsTr("应用筛选")
                enabled: !historyService.compareBusy
                onClicked: root.applyFilters()
            }
            ThemedButton {
                text: historyService.compareBusy ? qsTr("正在对比…") : qsTr("刷新结果")
                enabled: !historyService.compareBusy && root.selectedBaseline.length > 0
                         && root.selectedCurrent.length > 0 && root.selectedBaseline !== root.selectedCurrent
                onClicked: {
                    root.applyFilters()
                }
            }
            ThemedButton {
                text: qsTr("取消")
                visible: historyService.compareBusy
                onClicked: historyService.cancelCompare()
            }
        }
        Label {
            Layout.fillWidth: true
            visible: root.filterError.length > 0 || historyService.errorText.length > 0
            text: root.filterError.length ? root.filterError : historyService.errorText
            color: theme.error
            elide: Text.ElideRight
        }

        RowLayout {
            Layout.fillWidth: true
            spacing: 10
            Repeater {
                model: [
                    {label: qsTr("检测到变化"), value: historyService.diffTotalCount, color: theme.accent},
                    {label: qsTr("新增项目"), value: historyService.diffCountAdded, color: theme.accent},
                    {label: qsTr("已移除项目"), value: historyService.diffCountRemoved, color: theme.error},
                    {label: qsTr("占用增加"), value: historyService.diffCountGrew, color: theme.warn},
                    {label: qsTr("占用减少"), value: historyService.diffCountShrank, color: theme.textMuted}
                ]
                delegate: Rectangle {
                    required property var modelData
                    Layout.fillWidth: true
                    Layout.preferredHeight: 62
                    radius: 5
                    color: theme.surface
                    border.color: theme.border
                    ColumnLayout {
                        anchors.fill: parent
                        anchors.margins: 10
                        spacing: 4
                        Label { text: modelData.label; color: theme.textMuted }
                        Label {
                            text: modelData.value
                            color: modelData.color
                            font.pixelSize: metrics.body + 5
                            font.weight: Font.DemiBold
                        }
                    }
                }
            }
        }

        Rectangle {
            Layout.fillWidth: true
            Layout.fillHeight: true
            color: theme.surface
            border.color: theme.border
            radius: 5
            ColumnLayout {
                anchors.fill: parent
                anchors.margins: 8
                spacing: 0
                RowLayout {
                    Layout.fillWidth: true
                    Layout.preferredHeight: 34
                    Label { Layout.fillWidth: true; text: qsTr("名称"); color: theme.textMuted; leftPadding: 8 }
                    Label { Layout.preferredWidth: 96; text: qsTr("变化"); color: theme.textMuted }
                    Label { Layout.preferredWidth: 130; text: qsTr("原占用"); color: theme.textMuted; horizontalAlignment: Text.AlignRight }
                    Label { Layout.preferredWidth: 130; text: qsTr("新占用"); color: theme.textMuted; horizontalAlignment: Text.AlignRight }
                    Label { Layout.preferredWidth: 140; text: qsTr("占用变化"); color: theme.textMuted; horizontalAlignment: Text.AlignRight; rightPadding: 12 }
                }
                Rectangle { Layout.fillWidth: true; Layout.preferredHeight: 1; color: theme.border }
                 ListView {
                 id: diffList
                Layout.fillWidth: true
                Layout.fillHeight: true
                clip: true
                spacing: 2
                 model: treeRows
                 delegate: Rectangle {
                     id: diffRow
                     required property int index
                     required property string path
                     required property string name
                     required property bool isDirectory
                     required property bool hasChildren
                     required property bool expanded
                     required property bool childrenLoaded
                     required property int depth
                     required property string kind
                     required property string kindText
                     required property string oldSizeText
                     required property string newSizeText
                     required property double delta
                     required property string deltaDisplayText
                     required property bool isMore
                     required property string loadParent
                    width: diffList.width
                     height: 40
                    color: root.selectedRow === index ? theme.controlHover
                         : hoverHandler.hovered ? theme.controlHover : theme.surface
                    border.color: root.selectedRow === index ? theme.accent : "transparent"
                    radius: 3
                    HoverHandler { id: hoverHandler }
                     TapHandler {
                         onTapped: {
                             if (isMore) {
                                 const parentPath = loadParent
                                 const loaded = (root.treeCache[parentPath] || []).filter(row => !row.isMore).length
                                 root.pendingTreePath = parentPath
                                 root.runComparison(root.filterText, parentPath,
                                                    Math.floor(loaded / historyService.diffPageCount))
                             } else {
                                 root.selectedRow = index
                             }
                         }
                         onDoubleTapped: {
                             if (!isMore) root.toggleTreeRow(index, path, hasChildren, expanded, childrenLoaded)
                         }
                     }
                    RowLayout {
                        anchors.fill: parent
                        anchors.leftMargin: 8
                        anchors.rightMargin: 12
                        spacing: 6
                        Label {
                            Layout.leftMargin: depth * 18
                            Layout.preferredWidth: 22
                            text: isMore ? "" : isDirectory && hasChildren ? (expanded ? "▾" : "▸") : ""
                            color: theme.textMuted
                            horizontalAlignment: Text.AlignHCenter
                            TapHandler {
                                onTapped: root.toggleTreeRow(index, path, hasChildren, expanded, childrenLoaded)
                            }
                        }
                        Label {
                            Layout.fillWidth: true
                            text: name
                            color: isMore ? theme.accent : theme.text
                            elide: Text.ElideMiddle
                        }
                        Label {
                            Layout.preferredWidth: 96
                            text: kindText
                            color: kind === "grew" ? theme.warn
                                 : kind === "added" ? theme.accent
                                 : kind === "removed" ? theme.error : theme.textMuted
                        }
                        Label { Layout.preferredWidth: 130; text: oldSizeText; color: theme.textMuted; horizontalAlignment: Text.AlignRight }
                        Label { Layout.preferredWidth: 130; text: newSizeText; color: theme.text; horizontalAlignment: Text.AlignRight }
                        Label {
                            Layout.preferredWidth: 140
                            text: deltaDisplayText
                            color: delta > 0 ? theme.warn : delta < 0 ? theme.accent : theme.textMuted
                            horizontalAlignment: Text.AlignRight
                        }
                    }
                    Rectangle {
                        anchors.left: parent.left
                        anchors.right: parent.right
                        anchors.bottom: parent.bottom
                        height: 1
                        color: theme.border
                        visible: root.selectedRow !== index
                    }
                }
            }
            }
            Label {
                anchors.centerIn: parent
                visible: treeRows.count === 0 && !historyService.compareBusy
                text: historyService.errorText.length ? historyService.errorText : qsTr("没有符合条件的变化项目")
                color: historyService.errorText.length ? theme.error : theme.textMuted
            }
        }

        RowLayout {
            Layout.fillWidth: true
            Label {
                Layout.fillWidth: true
                text: historyService.compareBusy ? qsTr("正在读取并比较快照…")
                      : qsTr("双击目录或点击展开箭头查看子项")
                color: historyService.compareBusy ? theme.warn : theme.textMuted
            }
            ThemedButton {
                text: qsTr("重新选择快照")
                enabled: !historyService.compareBusy
                onClicked: {
                    root.selectedBaseline = ""
                    root.selectedCurrent = ""
                    root.currentDirectory = ""
                    root.filterText = ""
                    root.treeRows.clear()
                    root.treeCache = ({})
                    root.treeBaseline = ""
                    root.treeCurrent = ""
                    filterField.text = ""
                    historyService.setBaseline("")
                    historyService.setCurrent("")
                    historyService.cancelCompare()
                }
            }
        }
    }
}
