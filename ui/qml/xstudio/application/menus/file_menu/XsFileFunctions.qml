
import QtQuick
import QuickFuture 1.0
import QuickPromise 1.0

import xstudio.qml.helpers 1.0
import xstudio.qml.models 1.0
import xstudio.qml.clipboard 1.0
import xStudio 1.0

Item {


    /**************************************************************

    COMMON FUNCTIONS

    ****************************************************************/
    XsPreference {
        id: checkUnsaved
        path: "/ui/qml/check_unsaved_session"
    }

    function newSession() {
        studio.newSession("New Session")
        studio.clearImageCache()
    }

    function modSaveWarning(incoming) {
        if (sessionPath != undefined) {
            return incoming.replace("This Session has been modified", "This Session (" + sessionPath + ") has been modified")
        }
        return incoming
    }

    function newSessionWithCheck() {

        if (theSessionData.modified) {

            dialogHelpers.multiChoiceDialog(
                newSessionWithCheckCallback,
                "New Session",
                modSaveWarning("This Session has been modified. Would you like to save it before loading a new one?"),
                ["Cancel", "Don't Save", "Save"],
                undefined)
        } else {
            newSession()
        }

    }

    function newSessionWithCheckCallback(response, chaser) {
        if (response == "Save") {
            saveSessionCheck(newSession)
        } else if (response == "Don't Save") {
            newSession()
        }
    }

    function exportSequencePath(chaserFunc=undefined) {
        dialogHelpers.showFileDialog(
            function(fileUrl, undefined, func) {
                exportSequence(fileUrl, "", func)
            },
            defaultSessionFolder(),
            "Export Sequence",
            ".otio",
            ["All Files (*.*)"].concat(theSessionData.getTimelineExportTypes()),
            false,
            false,
            chaserFunc
        )
    }

    function exportSequence(path, type, chaserFunc) {
        if (path == false) return; // save was cancelled

        Future.promise(theSessionData.exportOTIO(sessionSelectionModel.selectedIndexes[0], path, type)).then(function(result){
            if (chaserFunc != undefined) chaserFunc(result)
            },
            function (err) {
                dialogHelpers.errorDialogFunc("Export Sequence Failed", err)
            }
        )
    }

    function sessionSavePath(path) {
        const name = String(path)
        return /\.xs[tz]$/i.test(name) ? name : name + (sessionCompression ? ".xsz" : ".xst")
    }

    function exportSelection() {
        const ids = []
        const indexes = sessionSelectionModel.selectedIndexes
        for (const index of indexes) {
            const playlist = theSessionData.getPlaylistIndex(index)
            const id = playlist.valid && theSessionData.get(playlist, "containerUuidRole")
            if (!id) break
            ids.push(id)
        }
        if (!ids.length || ids.length !== indexes.length) {
            dialogHelpers.errorDialogFunc("Save Selection Failed", "Select a playlist to export.")
            return null
        }
        return { session: theSessionData.sessionActorAddr, ids: ids }
    }

    // Set overwrite only when the user has already agreed to replace this file.
    // It is ignored if the file name changes here: that is a different file.
    function saveSelectionAs(path, folder, chaserFunc, overwrite) {
        if (path === false) return
        const selection = exportSelection()
        const target = sessionSavePath(path)
        if (selection)
            saveToPath(target, selection, chaserFunc, overwrite === true && target === String(path))
    }

    function saveSessionAs(path, folder, chaserFunc, overwrite) {
        if (path === false) return
        const target = sessionSavePath(path)
        saveToPath(target, null, chaserFunc, overwrite === true && target === String(path))
    }

    function confirmOverwrite(path, selection, chaserFunc) {
        dialogHelpers.multiChoiceDialog(
            function(response) {
                if (response === "Overwrite") saveToPath(path, selection, chaserFunc, true)
            },
            "Overwrite Session", "Overwrite " + helpers.pathFromURL(path) + "?",
            ["Cancel", "Overwrite"], undefined)
    }

    function saveToPath(path, selection, chaserFunc, overwrite) {
        const future = selection
            ? theSessionData.saveSelectionFuture(path, selection.session, selection.ids, overwrite)
            : theSessionData.saveFuture(path, [], overwrite)
        Future.promise(future).then(function(result) {
            if (result === "") {
                newRecentPath(path)
                if (chaserFunc != undefined) chaserFunc()
            } else if (!overwrite && result === "file_exists") {
                confirmOverwrite(path, selection, chaserFunc)
            } else {
                dialogHelpers.errorDialogFunc("Save Session Failed", result)
            }
        })
    }

    function saveOverwriteCallback(response, chaserFunc) {
        if (response == "Save As...") {
            saveSessionNewPath(chaserFunc)
        } else if (response == "Overwrite") {
            saveToPath(String(sessionPath), null, chaserFunc, true)
        }
    }

    function saveSessionCheck(chaserFunc) {
        if (sessionPath == undefined) {
            saveSessionNewPath(chaserFunc)
        } else if (sessionMTime.getTime() != helpers.getFileMTime(sessionPath).getTime()) {
            dialogHelpers.multiChoiceDialog(
                saveOverwriteCallback,
                "Session File Modified",
                "This session file \"" + sessionPath + "\" has been modified by something or someone else! Saving now could erase their work. Click Save As ... to write to an alternate file instead.",
                ["Cancel", "Save As..."],
                chaserFunc
                )
        } else {
            saveToPath(String(sessionPath), null, chaserFunc, true)
        }
    }

    function saveSessionNewPath(chaserFunc) {
        chooseSessionPath(null, chaserFunc)
    }

    function saveSelectionNewPath(chaserFunc) {
        const selection = exportSelection()
        if (selection) chooseSessionPath(selection, chaserFunc)
    }

    function chooseSessionPath(selection, chaserFunc) {
        dialogHelpers.showFileDialog(
            function(path, folder) {
                if (path === false) return
                const target = sessionSavePath(path)
                if (helpers.urlExists(target))
                    confirmOverwrite(target, selection, chaserFunc)
                else
                    saveToPath(target, selection, chaserFunc, false)
            },
            defaultSessionFolder(),
            "Save Session",
            sessionCompression ? "xsz" : "xst",
            ["xStudio (*.xst *.xsz)"],
            false,
            false,
            chaserFunc,
            true)
    }

    function doLoadSession(path) {

        if (path == false) return; // load was cancelled

        Future.promise(studio.loadSessionFuture(path)).then(function(result) {
            if (result != true) {
                dialogHelpers.errorDialogFunc("Load Session Failed", result)
            } else {
                newRecentPath(path)
            }})
    }

    function doImportSession(path) {

        if (path == false) return; // load was cancelled

        Future.promise(theSessionData.importFuture(path, null)).then(
            function(result) {
                newRecentPath(path)
            })
    }

    function doImportOTIO(path) {

        if (path == false) return; // import was cancelled in file dialog

        let index=null

        if(index == null) {
            // create new playlist..
            index = theSessionData.createPlaylist("Imported OTIO")
        }

        Future.promise(index.model.handleDropFuture(Qt.CopyAction, {"text/uri-list": path}, index)).then(
            function(quuids){}
        )
    }

    function loadSession() {

        dialogHelpers.showFileDialog(
            doLoadSession,
            defaultSessionFolder(),
            "Open Session",
            "xst",
            ["xStudio (*.xst *.xsz)"],
            true,
            false)

    }

    property var file_to_load

    function loadSessionPath() {
        doLoadSession(file_to_load)
    }

    function loadSessionPathWithCheckCallback(result) {
        if (result == "Don't Save") {
            loadSessionPath()
        } else if (result == "Save") {
            saveSessionCheck(loadSessionPath)
        }
    }

    function loadSessionFile(session_file_path, file_name) {
        if (theSessionData.modified) {
            file_to_load = session_file_path
            dialogHelpers.multiChoiceDialog(
                loadSessionPathWithCheckCallback,
                "Load Snapshot Session",
                modSaveWarning("This Session has been modified. Would you like to save it before loading " + file_name + " ?"),
                ["Cancel", "Don't Save", "Save"],
                undefined)
        } else {
            doLoadSession(session_file_path)
        }
    }

    function loadSessionWithCheck() {

        if (theSessionData.modified) {
            dialogHelpers.multiChoiceDialog(
                loadSessionWithCheckCallback,
                "Load Session",
                modSaveWarning("This Session has been modified. Would you like to save it before loading a new one?"),
                ["Cancel", "Don't Save", "Save"],
                undefined)
        } else {
            loadSession()
        }

    }

    function loadSessionWithCheckCallback(result) {
        if (result == "Don't Save") {
            loadSession()
        } else if (result == "Save") {
            saveSessionCheck(loadSession)
        }
    }

    function loadMedia(media_urls) {

        dialogHelpers.showFileDialog(
            loadMediaCallback,
            defaultMediaFolder,
            "Select Media Files",
            undefined,
            ["Media files ("+helpers.validMediaExtensions()+")", "All files (*)" ],
            true,
            true)

    }

    function loadMediaCallback(media_urls, folder) {

        if (media_urls === false) return

        let uris = ""
        media_urls.forEach(function (item, index) {
            uris = uris + String(item) +"\n"
        })

        var index = currentMediaContainerIndex

        if(!index.valid) {
            // create new playlist..
            index = theSessionData.createPlaylist(theSessionData.getNextName("Playlist {}"))
        }

        callbackTimer.setTimeout(function(capture) { return function(){
            Future.promise(
                capture.model.handleDropFuture(Qt.CopyAction, {"text/uri-list": uris}, capture)
            ).then(function(quuids){
                mediaSelectionModel.selectFirstNewMedia(index, quuids)
            }) }}(index), 100
        );

        defaultMediaFolder = folder
    }

    function addSessionFromClipboard() {
        if (clipboard.text) {
            doImportSession(helpers.QUrlFromPosixPath(clipboard.text))
        }
    }

    function addMediaFromClipboard() {
        if (clipboard.data) {
            var index = sessionSelectionModel.currentIndex
            if (!index.valid) {
                index = theSessionData.createPlaylist("Add Media")
            } else if (mediaSelectionModel.selectedIndexes.length) {
                index = mediaSelectionModel.selectedIndexes[0]
            }
            Future.promise(index.model.handleDropFuture(Qt.CopyAction, clipboard.data, index)).then(function(quuids){
                mediaSelectionModel.selectFirstNewMedia(index, quuids)
            })
        }
    }

    function doQuit() {
        Qt.quit()
    }

    function quitWithCheckCallback(response) {
        if (response == "Quit Without Saving") {
            doQuit()
        } else if (response == "Save and Quit") {
            saveSessionCheck(doQuit)
        }
    }



    function quitWithCheck() {

        if (theSessionData.modified && checkUnsaved.value) {
            dialogHelpers.multiChoiceDialog(
                quitWithCheckCallback,
                "Quit xSTUDIO",
                modSaveWarning("This Session has been modified. Would you like to save it before closing xSTUDIO?"),
                ["Cancel", "Quit Without Saving", "Save and Quit"],
                undefined)
        } else {
            doQuit()
        }

    }

    function importSession() {
        dialogHelpers.showFileDialog(
            doImportSession,
            defaultSessionFolder(),
            "Import Session",
            "xst",
            ["xStudio (*.xst *.xsz)"],
            true,
            false)
    }

    function importOTIO() {
        dialogHelpers.showFileDialog(
            doImportOTIO,
            defaultSessionFolder(),
            "Import OTIO",
            "",
            ["All files (*)"],
            true,
            false)
    }

    function exportNotedToCSV() {
        dialogHelpers.showFileDialog(
            function(path) {
                if (path)
                    Future.promise(
                        theSessionData.getBookmarksFuture(sessionSelectionModel.selectedIndexes)
                    ).then(function(result) {
                        Future.promise(
                            bookmarkModel.exportCSVFuture(path, true, true, result)
                        ).then(function(result) {
                            dialogHelpers.errorDialogFunc("Export Notes to CSV", result)
                        })
                    })
            },
            defaultSessionFolder(),
            "Export Notes to CSV",
            "csv",
            ["CSV (*.csv)"],
            false,
            false)

    }

    function defaultSessionFolder() {
        // pick most recent path
        if(recentFiles.length && typeof recentFiles[0] == "string") {
            let p = recentFiles[0]
            return p.substr(0, p.lastIndexOf("/"))
        }
        return ""
    }

    function newRecentPath(path) {
        let old = recentFiles
        if(old == undefined || !old.length){
            old = Array()
        }
        if(old.length) {
            // remove duplicate
            old = old.filter(function(value, index, arr){
                return value != path;
            });
        }
        // add to top
        old.unshift(path)

        //prune old entries
        if(old.length > 10)
            old.pop(old.length - 10)

        recentFiles = old

    }

    function getFileNameUsingLastIndexOf(path) {
        // Find the last index of either '\' or '/'
        const lastBackslashIndex = path.lastIndexOf('\\');
        const lastSlashIndex = path.lastIndexOf('/');

        // Choose the maximum index
        const lastIndex = Math.max(lastBackslashIndex, lastSlashIndex);

        // Extract the file name using substring
        const fileName = path.substring(lastIndex + 1);

        return fileName;
    }

    XsPreference {
        id: sessionLinkPrefix
        path: "/core/session/session_link_prefix"
    }

    function doCopySessionLink() {
        clipboard.text = sessionLinkPrefix.value + "xstudio://open_session?uri=" + helpers.encodedFromQUrl(sessionPath)
    }

    function copySessionLink() {

        if(theSessionData.modified) {
            saveSessionCheck(doCopySessionLink)
        } else {
            doCopySessionLink()
        }

    }

    // Make a connection to the 'recent_history' preference (i.e. recent files)
    XsModelProperty {
        id: recent_files
        role: "valueRole"
        index: globalStoreModel.searchRecursive("/ui/qml/recent_history", "pathRole")
    }
    property alias recentFiles: recent_files.value

    XsModelProperty {
        id: default_media_folder
        role: "valueRole"
        index: globalStoreModel.searchRecursive("/ui/qml/default_media_folder", "pathRole")
    }
    property alias defaultMediaFolder: default_media_folder.value

    XsModelProperty {
        id: session_compression
        role: "valueRole"
        index: globalStoreModel.searchRecursive("/core/session/compression", "pathRole")
    }
    property alias sessionCompression: session_compression.value

    property var sessionMTime: sessionProperties.values.mtimeRole
    property var sessionPathNative: sessionPath ? helpers.pathFromURL(sessionPath) : ""

    Clipboard {
        id: clipboard
    }

}

