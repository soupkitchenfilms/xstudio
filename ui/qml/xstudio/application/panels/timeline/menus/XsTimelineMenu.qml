import QtQuick

import xStudio 1.0
import xstudio.qml.helpers 1.0
import xstudio.qml.models 1.0
import xstudio.qml.viewport 1.0

XsPopupMenu {

    id: timelineMenu
    visible: false
    menu_model_name: "timeline_menu_"

    property var panelContext: helpers.contextPanel(timelineMenu)
    property var theTimeline: panelContext.theTimeline
    property var timelineSelection: theTimeline.timelineSelection

    Loader {
        id: selectionLoader
        active: !!timelineSelection && timelineSelection.selectedIndexes.length > 0
        sourceComponent: XsModelPropertyMap {
            index: timelineSelection && timelineSelection.selectedIndexes.length
                ? timelineSelection.selectedIndexes[0] : helpers.qModelIndex()
        }
    }
    readonly property var selectedItem: selectionLoader.item

    readonly property bool hasMarkedRange: !!selectedItem && selectedItem.index.valid &&
        timelineSelection.selectedIndexes.length === 1 &&
        ["Audio Track", "Video Track"].includes(selectedItem.values.typeRole) &&
        theTimeline.hasSequencePlayhead(selectedItem.index) &&
        !selectedItem.values.lockedRole && timelinePlayhead.enableLoopRange &&
        // With loop selection on, the loop is the selected track itself, not a mark.
        !theTimeline.loopSelection &&
        Number.isInteger(timelinePlayhead.loopStartFrame) &&
        timelinePlayhead.loopStartFrame >= selectedItem.values.trimmedStartRole &&
        Number.isInteger(timelinePlayhead.loopEndFrame) &&
        timelinePlayhead.loopEndFrame >= timelinePlayhead.loopStartFrame &&
        timelinePlayhead.loopEndFrame < selectedItem.values.trimmedStartRole + selectedItem.values.trimmedDurationRole
    readonly property int markedDuration: hasMarkedRange ? timelinePlayhead.loopEndFrame - timelinePlayhead.loopStartFrame + 1 : 0

    function insertionItem() {
        if (!selectedItem) return null
        const item = selectedItem.index
        if (item.valid && ["Clip", "Gap"].includes(selectedItem.values.typeRole) &&
            item.parent.valid && ["Audio Track", "Video Track"].includes(theSessionData.get(item.parent, "typeRole")) &&
            !theSessionData.get(item.parent, "lockedRole"))
            return item
        return null
    }

    function addMarker(new_name, button) {
        if (button == "Add") {
            theTimeline.markerModel().addMarker(
              timelinePlayhead.logicalFrame,
              theTimeline.timelineModel.model.get(theTimeline.timelineModel.rootIndex, "rateFPSRole"),
              new_name
            );
        }

        // When hitting Return within the dialog instead of pressing the "Add" button the
        // keyboard focus is in limbo, so force it back to the the timeline
        theTimeline.forceActiveFocus()
    }

    function createTracks(items, video=true) {
        for(let i=0;i<items.length;i++) {
            if(items[i] instanceof Object) {
                let t = theTimeline.addTrack(video ? "Video Track" : "Audio Track", true, items[i]["name"])[0]
                let c = items[i]["colour"]
                if(c != undefined)
                    theSessionData.set(t, c, "flagColourRole")
            } else {
                theTimeline.addTrack(video ? "Video Track" : "Audio Track", true, items[i])
            }
        }
    }


    Component.onCompleted: {
        helpers.setMenuPathPosition("Time Mode", "timeline_menu_", 1.9)
        helpers.setMenuPathPosition("Audio Mode", "timeline_menu_", 1.95)
        // need to reorder snippet menus..
        let rc = embeddedPython.sequenceMenuModel.rowCount();
        for(let i=0; i < embeddedPython.sequenceMenuModel.rowCount(); i++) {
            let fi = embeddedPython.sequenceMenuModel.index(i, 0)
            let si = embeddedPython.sequenceMenuModel.mapToSource(fi)
            let mp = si.model.get(si, "menuPathRole")
            helpers.setMenuPathPosition(mp,"timeline_menu_", 81 + ((1.0/rc)*i) )
        }
    }

   XsMenuModelItem {
        text: qsTr("Add Marker")
        menuPath: ""
        menuItemPosition: 1
        menuModelName: timelineMenu.menu_model_name
        panelContext: timelineMenu.panelContext
        hotkeyUuid: add_marker_hotkey.uuid
        onActivated: {
            dialogHelpers.textInputDialog(
                timelineMenu.addMarker,
                "Add Marker",
                "Enter a name.",
                "Marker",
                ["Cancel", "Add"])
        }
        onHotkeyActivated: {
           if (theTimeline.have_timeline && isPlayheadActive)
               dialogHelpers.textInputDialog(
                   timelineMenu.addMarker,
                   "Add Marker",
                   "Enter a name.",
                   "Marker",
                   ["Cancel", "Add"])
        }
   }

   XsMenuModelItem {
        text: qsTr("Hide Markers")
        menuItemType: "toggle"
        menuPath: ""
        menuItemPosition: 1.5
        menuModelName: timelineMenu.menu_model_name
        panelContext: timelineMenu.panelContext
        isChecked: hideMarkers
        onActivated: hideMarkers = !hideMarkers
    }

   XsMenuModelItem {
        text: qsTr("Frame")
        menuPath: "Time Mode"
        menuItemPosition: 1.0
        menuModelName: timelineMenu.menu_model_name
        panelContext: timelineMenu.panelContext

        menuItemType: "toggle"
        isChecked: timeMode == "frames"
        onActivated: timeMode = "frames"
    }

   XsMenuModelItem {
        text: qsTr("TimeCode")
        menuPath: "Time Mode"
        menuItemPosition: 2.0
        menuModelName: timelineMenu.menu_model_name
        panelContext: timelineMenu.panelContext

        menuItemType: "toggle"
        isChecked: timeMode == "timecode"
        onActivated: timeMode = "timecode"
    }

    XsMenuModelItem {
        text: qsTr("Play Audio from Audio Tracks")
        menuPath: "Audio Mode"
        menuItemPosition: 1.0
        menuModelName: timelineMenu.menu_model_name
        panelContext: timelineMenu.panelContext

        menuItemType: "toggle"
        isChecked: timelineProperties.values.audioModeRole == 0
        onActivated: timelineProperties.values.audioModeRole = 0
    }

    XsMenuModelItem {
        text: qsTr("Play Audio from Video Tracks")
        menuPath: "Audio Mode"
        menuItemPosition: 2.0
        menuModelName: timelineMenu.menu_model_name
        panelContext: timelineMenu.panelContext

        menuItemType: "toggle"
        isChecked: timelineProperties.values.audioModeRole == 1
        onActivated: timelineProperties.values.audioModeRole = 1
    }

    XsMenuModelItem {
        menuItemType: "divider"
        menuPath: ""
        menuItemPosition: 2
        menuModelName: timelineMenu.menu_model_name
    }

    // XsMenuModelItem {
    //     text: "Track Templates"
    //     menuPath: ""
    //     menuItemPosition: 3
    //     menuModelName: timelineMenu.menu_model_name
    //     panelContext: timelineMenu.panelContext
    //   }

    // XsMenuModelItem {
    //     text: "User Track Templates"
    //     menuPath: ""
    //     menuItemPosition: 4
    //     menuModelName: timelineMenu.menu_model_name
    //     panelContext: timelineMenu.panelContext
    //   }

    XsMenuModelItem {
        text: "Snippet"
        menuItemType: "divider"
        menuItemPosition: 80
        menuPath: ""
        menuModelName: timelineMenu.menu_model_name
    }

    Repeater {
        model: DelegateModel {
            model: embeddedPython.sequenceMenuModel
            delegate: Item {
                XsHotkey {
                    id: hk
                    name: nameRole
                    description: nameRole
                    componentName: "Sequence Snippets"
                    onActivated: embeddedPython.pyEvalFile(scriptPathRole)
                    sequence: menuHotKeyRole || null
                    context: ""+timelineMenu.panelContext
                }

                XsMenuModelItem {
                    hotkeyUuid: hk.uuid
                    text: nameRole
                    menuPath: menuPathRole
                    menuItemPosition: (index*0.01)+80
                    menuModelName: timelineMenu.menu_model_name
                    onActivated: embeddedPython.pyEvalFile(scriptPathRole)
                    panelContext: timelineMenu.panelContext
                }
            }
        }
    }

    XsMenuModelItem {
        menuItemType: "divider"
        menuPath: ""
        menuItemPosition: 99
        menuModelName: timelineMenu.menu_model_name
    }

    XsMenuModelItem {
        text: qsTr("Dump JSON")
        menuPath: "Debug"
        menuItemPosition: 100
        menuModelName: timelineMenu.menu_model_name
        onActivated: {
            console.log(theTimeline.timelineModel.rootIndex)
            console.log(theTimeline.timelineModel.rootIndex.model.get(theTimeline.timelineModel.rootIndex, "jsonTextRole"))
        }
        panelContext: timelineMenu.panelContext
    }

    XsPreference {
        id: createTrack
        path: "/core/sequence/create_tracks"
    }

    Repeater {
        model: createTrack.value
        Item {
            XsMenuModelItem {
                text: modelData["name"]
                menuItemType: "button"
                menuPath: "Track Templates"
                menuItemPosition: index
                menuModelName: timelineMenu.menu_model_name
                onActivated: {
                    createTracks(modelData["video tracks"])
                    createTracks(modelData["audio tracks"], false)
                }
                Component.onCompleted: {
                    if(!index)
                        setMenuPathPosition("Track Templates", 3)
                }
            }
        }
    }

    XsPreference {
        id: createTrackUser
        path: "/core/sequence/create_tracks_user"
    }

    Repeater {
        model: createTrackUser.value
        Item {
            XsMenuModelItem {
                text: modelData["name"]
                menuItemType: "button"
                menuPath: "User Track Templates"
                menuItemPosition: index
                menuModelName: timelineMenu.menu_model_name
                onActivated: {
                    createTracks(modelData["video tracks"])
                    createTracks(modelData["audio tracks"], false)
                }
                Component.onCompleted: {
                    if(!index)
                        setMenuPathPosition("User Track Templates", 4)
                }
            }
        }
    }


    // SKF 0019: the "Adjust"/"State" edit menu shipped commented out; every
    // backing function below exists in XsTimeline.qml (three items whose
    // functions no longer exist were left out).
    XsMenuModelItem {
        text: qsTr("Move Left")
        menuPath: "Adjust"
        menuItemPosition: 3
        menuModelName: timelineMenu.menu_model_name
        onActivated: {
            if(timelineSelection.selectedIndexes.length) {
                theTimeline.moveItem(timelineSelection.selectedIndexes[0], -1)
            }
        }
        panelContext: timelineMenu.panelContext
    }
    XsMenuModelItem {
        text: qsTr("Move Right")
        menuPath: "Adjust"
        menuItemPosition: 4
        menuModelName: timelineMenu.menu_model_name
        onActivated: {
            if(timelineSelection.selectedIndexes.length) {
                theTimeline.moveItem(timelineSelection.selectedIndexes[0], 1)
            }
        }
        panelContext: timelineMenu.panelContext
    }
    XsMenuModelItem {
        text: qsTr("Fit Selection")
        menuPath: ""
        menuItemPosition: 1
        menuModelName: timelineMenu.menu_model_name
        onActivated: theTimeline.fitItems(timelineSelection.selectedIndexes)
        panelContext: timelineMenu.panelContext
    }
    XsMenuModelItem {
        text: qsTr("Align Left")
        menuPath: "Adjust"
        menuItemPosition: 5
        menuModelName: timelineMenu.menu_model_name
        onActivated: theTimeline.leftAlignItems(timelineSelection.selectedIndexes)
        panelContext: timelineMenu.panelContext
    }
    XsMenuModelItem {
        text: qsTr("Align Right")
        menuPath: "Adjust"
        menuItemPosition: 6
        menuModelName: timelineMenu.menu_model_name
        onActivated: theTimeline.rightAlignItems(timelineSelection.selectedIndexes)
        panelContext: timelineMenu.panelContext
    }
    XsMenuModelItem {
        text: qsTr("Move Range to Playhead")
        menuPath: "Adjust"
        menuItemPosition: 7
        menuModelName: "timeline_track_menu_"
        enabled: timelineMenu.hasMarkedRange && Number.isInteger(timelinePlayhead.logicalFrame) &&
            timelinePlayhead.logicalFrame >= selectedItem.values.trimmedStartRole &&
            (timelinePlayhead.logicalFrame + markedDuration <= timelinePlayhead.loopStartFrame ||
             timelinePlayhead.logicalFrame > timelinePlayhead.loopEndFrame) &&
            timelinePlayhead.logicalFrame < timelinePlayhead.durationFrames
        onActivated: {
            if (enabled && selectedItem && theTimeline.hasSequencePlayhead(selectedItem.index))
                theTimeline.moveItemFrames(selectedItem.index, timelinePlayhead.loopStartFrame,
                    timelineMenu.markedDuration, timelinePlayhead.logicalFrame, true)
        }
        panelContext: timelineMenu.panelContext
    }
    XsMenuModelItem {
        text: qsTr("Delete")
        menuPath: "Adjust"
        menuItemPosition: 8
        menuModelName: timelineMenu.menu_model_name
        onActivated: theTimeline.deleteItems(timelineSelection.selectedIndexes)
        panelContext: timelineMenu.panelContext
    }
    XsMenuModelItem {
        text: qsTr("Delete Range")
        menuPath: "Adjust"
        menuItemPosition: 9
        menuModelName: "timeline_track_menu_"
        enabled: timelineMenu.hasMarkedRange
        onActivated: {
            if (enabled && selectedItem && theTimeline.hasSequencePlayhead(selectedItem.index))
                theTimeline.deleteItemFrames(selectedItem.index, timelinePlayhead.loopStartFrame, timelineMenu.markedDuration)
        }
        panelContext: timelineMenu.panelContext
    }
    XsMenuModelItem {
        text: qsTr("Undo")
        menuPath: "Adjust"
        menuItemPosition: 10
        menuModelName: timelineMenu.menu_model_name
        onActivated: theTimeline.undo(viewedMediaSetProperties.index)
        panelContext: timelineMenu.panelContext
    }
    XsMenuModelItem {
        text: qsTr("Redo")
        menuPath: "Adjust"
        menuItemPosition: 11
        menuModelName: timelineMenu.menu_model_name
        onActivated: theTimeline.redo(viewedMediaSetProperties.index)
        panelContext: timelineMenu.panelContext
    }
    XsMenuModelItem {
        text: qsTr("Enable")
        menuPath: "State"
        menuItemPosition: 12
        menuModelName: timelineMenu.menu_model_name
        onActivated: theTimeline.enableItems(timelineSelection.selectedIndexes, true)
        panelContext: timelineMenu.panelContext
    }
    XsMenuModelItem {
        text: qsTr("Disable")
        menuPath: "State"
        menuItemPosition: 12
        menuModelName: timelineMenu.menu_model_name
        onActivated: theTimeline.enableItems(timelineSelection.selectedIndexes, false)
        panelContext: timelineMenu.panelContext
    }
   XsMenuModelItem {
        text: qsTr("Lock")
        menuPath: "State"
        menuItemPosition: 12.5
        menuModelName: timelineMenu.menu_model_name
        onActivated: theTimeline.lockItems(timelineSelection.selectedIndexes, true)
        panelContext: timelineMenu.panelContext
    }
    XsMenuModelItem {
        text: qsTr("Unlock")
        menuPath: "State"
        menuItemPosition: 12.5
        menuModelName: timelineMenu.menu_model_name
        onActivated: theTimeline.lockItems(timelineSelection.selectedIndexes, false)
        panelContext: timelineMenu.panelContext
    }
    component InsertionActions: Item {
        id: insertionActions
        required property string modelName

        XsMenuModelItem {
            text: qsTr("Add Media")
            menuPath: "Adjust"
            menuItemPosition: 13
            menuModelName: insertionActions.modelName
            onActivated: {
                const item = timelineMenu.insertionItem()
                if (!item || !mediaSelectionModel.selectedIndexes.length) return
                const media = mediaSelectionModel.selectedIndexes[0]
                if (media.valid && theSessionData.get(media, "typeRole") === "Media")
                    theTimeline.insertSelectedMedia(item, media)
            }
            panelContext: timelineMenu.panelContext
        }
        XsMenuModelItem {
            text: qsTr("Add Gap")
            menuPath: "Adjust"
            menuItemPosition: 14
            menuModelName: insertionActions.modelName
            onActivated: {
                const item = timelineMenu.insertionItem()
                if (item)
                    theTimeline.addGap(item.parent, item.row)
            }
            panelContext: timelineMenu.panelContext
        }
    }
    InsertionActions { modelName: "timeline_clip_menu_" }
    InsertionActions { modelName: "timeline_gap_menu_" }
    XsMenuModelItem {
        text: qsTr("Split")
        menuPath: "Adjust"
        menuItemPosition: 15
        menuModelName: "timeline_clip_menu_"
        onActivated: {
            if (timelineSelection.selectedIndexes.length)
                theTimeline.splitClips([timelineSelection.selectedIndexes[0]])
        }
        panelContext: timelineMenu.panelContext
    }
    XsMenuModelItem {
        text: qsTr("Duplicate")
        menuPath: "Adjust"
        menuItemPosition: 16
        menuModelName: timelineMenu.menu_model_name
        onActivated: {
            let indexes = timelineSelection.selectedIndexes
            for(let i=0;i<indexes.length; i++) {
                theSessionData.duplicateRows(indexes[i].row, 1, indexes[i].parent)
            }
        }
        panelContext: timelineMenu.panelContext
    }
}
