package com.cleiltonbr.moheuropeanassault

import android.app.Activity
import android.app.ActivityManager
import android.os.Build
import android.content.Intent
import android.hardware.input.InputManager
import android.net.Uri
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.provider.DocumentsContract
import android.database.Cursor
import android.view.Gravity
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.widget.Button
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import androidx.core.content.FileProvider
import java.io.BufferedOutputStream
import java.io.File
import java.io.FileInputStream
import java.io.FileOutputStream
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

class MainActivity : Activity(), SurfaceHolder.Callback {
    private external fun nativeStatus(): String
    private external fun nativeStart(surface: Surface)
    private external fun nativeStop()
    private external fun nativeSurfaceLost()
    private external fun nativeShutdown()
    private external fun nativeSetGameDirectory(path: String)
    private external fun nativeConfigureLogging(directory: String)
    private external fun nativeRequestGameStart()
    private external fun nativeSetPadState(
        buttons: Int, a: Int, b: Int, x: Int, y: Int, black: Int, white: Int,
        lt: Int, rt: Int, lx: Int, ly: Int, rx: Int, ry: Int
    )

    private lateinit var status: TextView
    private lateinit var touchControls: TouchControls
    private val touchState = PadState()
    private val padState = PadState()
    private val autoState = PadState()
    private var physicalPadConnected = false
    private var autopilot: Autopilot? = null

    private fun forwardMergedPad() {
        val merged = PadState()
        merged.mergeFrom(touchState)
        merged.mergeFrom(padState)
        merged.mergeFrom(autoState)
        nativeSetPadState(
            merged.buttons,
            merged.analog[PadAnalog.A], merged.analog[PadAnalog.B],
            merged.analog[PadAnalog.X], merged.analog[PadAnalog.Y],
            merged.analog[PadAnalog.BLACK], merged.analog[PadAnalog.WHITE],
            merged.analog[PadAnalog.LT], merged.analog[PadAnalog.RT],
            merged.lx, merged.ly, merged.rx, merged.ry)
    }

    private val deviceListener = object : InputManager.InputDeviceListener {
        override fun onInputDeviceAdded(id: Int) = updateTouchVisibility()
        override fun onInputDeviceRemoved(id: Int) = updateTouchVisibility()
        override fun onInputDeviceChanged(id: Int) = updateTouchVisibility()
    }

    private fun updateTouchVisibility() {
        physicalPadConnected = GamepadInput.isGamepadConnected()
        if (physicalPadConnected) {
            touchControls.releaseAll()
            touchState.clear()
        }
        touchControls.visibility = if (physicalPadConnected) View.GONE else View.VISIBLE
        forwardMergedPad()
    }
    private val handler = Handler(Looper.getMainLooper())
    private val importRequest = 401
    private val refreshStatus = object : Runnable {
        override fun run() {
            if (::status.isInitialized) status.text = "Medal of Honor: European Assault\n\n" + nativeStatus()
            handler.postDelayed(this, 700)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        // Capture Android's native tombstone before starting a fresh native session.
        captureHistoricalExitInfo()
        System.loadLibrary("moh_android")
        // Stop requested from the "Parar jogo" notification action: shut
        // the game down without building the UI or starting a renderer.
        // (When the activity is alive in the background the same request
        // arrives via onNewIntent instead.)
        if (intent?.action == GameService.ACTION_STOP_GAME) {
            appendLocalLog("Background: stop requested from notification; stopping game")
            nativeStop()
            stopBackgroundService()
            finish()
            return
        }
        // Preserve the previous process diagnostics before starting a fresh log.
        // A native crash kills the process; the user must relaunch the app to share it.
        val previousLog = File(filesDir, "moh-runtime.log")
        val previousMarker = File(filesDir, "moh-crash.marker")
        try {
            val previousText = if (previousLog.isFile) previousLog.readText() else ""
            val hadCrash = previousMarker.exists() ||
                previousText.contains("FATAL NATIVE SIGNAL:") ||
                previousText.contains("FATAL JAVA EXCEPTION")
            if (hadCrash) {
                File(filesDir, "moh-runtime-previous.log").writeText(previousText)
                if (previousMarker.exists()) {
                    File(filesDir, "moh-crash-previous.marker").writeText(previousMarker.readText())
                }
            }
            previousMarker.delete()
            previousLog.delete()
        } catch (_: Exception) { }
        nativeConfigureLogging(filesDir.absolutePath)
        appendLocalLog("Diagnostics: new app session; previous crash diagnostics preserved when present")
        Thread.setDefaultUncaughtExceptionHandler { thread, error ->
            appendLocalLog("FATAL JAVA EXCEPTION on " + thread.name + ": " + android.util.Log.getStackTraceString(error))
            val marker = File(filesDir, "moh-crash.marker")
            try { marker.writeText("java-crash\n") } catch (_: Exception) { }
            android.os.Process.killProcess(android.os.Process.myPid())
        }
        appendLocalLog("App: onCreate")
        nativeSetGameDirectory(File(filesDir, "game").absolutePath)

        val root = FrameLayout(this)
        val rendererSurface = SurfaceView(this)
        rendererSurface.holder.addCallback(this)
        root.addView(rendererSurface, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))

        touchControls = TouchControls(this)
        touchControls.listener = object : TouchControls.Listener {
            override fun onPadState(state: PadState) {
                if (physicalPadConnected) return // physical pad owns the input
                touchState.buttons = state.buttons
                touchState.analog = state.analog.copyOf()
                touchState.lx = state.lx; touchState.ly = state.ly
                touchState.rx = state.rx; touchState.ry = state.ry
                forwardMergedPad()
            }
        }
        root.addView(touchControls, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT))
        updateTouchVisibility()
        (getSystemService(INPUT_SERVICE) as InputManager)
            .registerInputDeviceListener(deviceListener, handler)

        // Lote D: status/log recolhível — uma linha no topo (toque para
        // expandir/recolher), nunca cobrindo os botões do controle.
        var statusExpanded = false
        status = TextView(this).apply {
            text = "Medal of Honor: European Assault — importe a pasta do jogo."
            textSize = 12f
            gravity = Gravity.CENTER
            maxLines = 1
            ellipsize = android.text.TextUtils.TruncateAt.END
            setPadding(24, 8, 24, 8)
            setBackgroundColor(0x66000000.toInt())
            setOnClickListener {
                statusExpanded = !statusExpanded
                maxLines = if (statusExpanded) 12 else 1
                setBackgroundColor(if (statusExpanded) 0xCC000000.toInt() else 0x66000000.toInt())
            }
        }
        root.addView(status, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.WRAP_CONTENT, Gravity.TOP))

        val actions = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(8, 4, 8, 8)
        }
        val startButton = Button(this).apply {
            text = "INICIAR"
            setOnClickListener {
                appendLocalLog("UI: start button tapped")
                nativeRequestGameStart()
                // Keep the game alive when the app goes to the background
                // (foreground service + wake lock). If the service cannot
                // start, the game still works in the foreground only.
                startBackgroundService()
                Toast.makeText(this@MainActivity, "Inicialização do jogo solicitada.", Toast.LENGTH_SHORT).show()
            }
        }
        val importButton = Button(this).apply {
            text = "IMPORTAR"
            setOnClickListener {
                val intent = Intent(Intent.ACTION_OPEN_DOCUMENT_TREE).apply {
                    addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_GRANT_PERSISTABLE_URI_PERMISSION)
                }
                startActivityForResult(intent, importRequest)
            }
        }
        val shareLogsButton = Button(this).apply {
            text = "LOGS"
            setOnClickListener { shareDiagnostics() }
        }
        val shareLogsZipButton = Button(this).apply {
            text = "LOG ZIP"
            setOnClickListener { shareDiagnosticsZip() }
        }
        val autopilotButton = Button(this).apply {
            text = "AUTOPILOT"
            setOnClickListener {
                val script = try {
                    assets.open("title_to_menu.padscript").bufferedReader().readText()
                } catch (e: Exception) { appendLocalLog("Autopilot: script missing: $e"); return@setOnClickListener }
                val errors = mutableListOf<String>()
                val ap = Autopilot(onLog = { msg -> appendLocalLog(msg) }) { state ->
                    autoState.buttons = state.buttons
                    autoState.analog = state.analog.copyOf()
                    autoState.lx = state.lx; autoState.ly = state.ly
                    autoState.rx = state.rx; autoState.ry = state.ry
                    forwardMergedPad()
                }
                if (ap.load(script, errors) <= 0) {
                    appendLocalLog("Autopilot: no steps ($errors)"); return@setOnClickListener
                }
                if (errors.isNotEmpty()) appendLocalLog("Autopilot: warnings: $errors")
                autopilot?.stop()
                autopilot = ap
                ap.start()
                Toast.makeText(this@MainActivity, "Autopilot a correr.", Toast.LENGTH_SHORT).show()
            }
        }
        // Lote D: menu recolhível — some ao iniciar (não cobre o controle)
        // e volta pelo botão MENU, sempre visível no centro inferior.
        val menuToggle = Button(this).apply {
            text = "MENU"
            textSize = 11f
            setOnClickListener {
                actions.visibility =
                    if (actions.visibility == View.VISIBLE) View.GONE else View.VISIBLE
            }
        }
        startButton.setOnClickListener {
            appendLocalLog("UI: start button tapped")
            nativeRequestGameStart()
            startBackgroundService()
            actions.visibility = View.GONE
            Toast.makeText(this@MainActivity, "Inicialização do jogo solicitada.", Toast.LENGTH_SHORT).show()
        }
        actions.addView(startButton)
        actions.addView(importButton)
        actions.addView(shareLogsButton)
        actions.addView(shareLogsZipButton)
        actions.addView(autopilotButton)
        root.addView(actions, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.BOTTOM or Gravity.CENTER_HORIZONTAL))
        root.addView(menuToggle, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.BOTTOM or Gravity.END))
        setContentView(root)
        handler.post(refreshStatus)
    }

    @Deprecated("Deprecated in Android API; retained for broad device compatibility")
    override fun onActivityResult(requestCode: Int, resultCode: Int, data: Intent?) {
        super.onActivityResult(requestCode, resultCode, data)
        if (requestCode != importRequest || resultCode != RESULT_OK) return
        val tree = data?.data ?: return
        try {
            contentResolver.takePersistableUriPermission(tree, Intent.FLAG_GRANT_READ_URI_PERMISSION)
            val gameDir = File(filesDir, "game")
            gameDir.deleteRecursively()
            gameDir.mkdirs()
            val rootId = DocumentsContract.getTreeDocumentId(tree)
            copyTreeDocument(tree, rootId, gameDir)
            nativeSetGameDirectory(gameDir.absolutePath)
            appendLocalLog("Import: copied game directory to " + gameDir.absolutePath)
            Toast.makeText(this, "Arquivos copiados. " +
                if (File(gameDir, "default.xbe").isFile) "default.xbe encontrado." else "default.xbe não encontrado.",
                Toast.LENGTH_LONG).show()
        } catch (e: Exception) {
            appendLocalLog("Import exception: " + android.util.Log.getStackTraceString(e))
            Toast.makeText(this, "Falha ao importar: ${e.message}", Toast.LENGTH_LONG).show()
        }
    }

    private fun copyTreeDocument(tree: Uri, documentId: String, destination: File) {
        val children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, documentId)
        val columns = arrayOf(DocumentsContract.Document.COLUMN_DOCUMENT_ID,
            DocumentsContract.Document.COLUMN_DISPLAY_NAME, DocumentsContract.Document.COLUMN_MIME_TYPE)
        contentResolver.query(children, columns, null, null, null)?.use { cursor: Cursor ->
            val idCol = cursor.getColumnIndexOrThrow(DocumentsContract.Document.COLUMN_DOCUMENT_ID)
            val nameCol = cursor.getColumnIndexOrThrow(DocumentsContract.Document.COLUMN_DISPLAY_NAME)
            val mimeCol = cursor.getColumnIndexOrThrow(DocumentsContract.Document.COLUMN_MIME_TYPE)
            while (cursor.moveToNext()) {
                val childId = cursor.getString(idCol)
                val safeName = File(cursor.getString(nameCol)).name
                if (safeName.isBlank() || safeName == "." || safeName == "..") continue
                val output = File(destination, safeName)
                if (cursor.getString(mimeCol) == DocumentsContract.Document.MIME_TYPE_DIR) {
                    output.mkdirs()
                    copyTreeDocument(tree, childId, output)
                } else {
                    val source = DocumentsContract.buildDocumentUriUsingTree(tree, childId)
                    contentResolver.openInputStream(source)?.use { input ->
                        FileOutputStream(output).use { out -> input.copyTo(out) }
                    }
                }
            }
        } ?: throw IllegalStateException("Não foi possível ler a pasta selecionada")
    }


    private fun captureHistoricalExitInfo() {
        val output = File(filesDir, "moh-exit-info-previous.txt")
        try {
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) {
                output.writeText("Historical process exit reasons require Android 11 (API 30) or newer.\n")
                return
            }
            val manager = getSystemService(ACTIVITY_SERVICE) as ActivityManager
            val exits = manager.getHistoricalProcessExitReasons(packageName, 0, 5)
            output.writeText(buildString {
                append("Android historical process exit information (newest first)\n")
                if (exits.isEmpty()) append("Android returned no historical exit records.\n")
                exits.forEachIndexed { index, info ->
                    append("#").append(index + 1)
                        .append(" timestamp=").append(info.timestamp)
                        .append(" reason=").append(info.reason)
                        .append(" status=").append(info.status)
                        .append(" importance=").append(info.importance)
                        .append(" pid=").append(info.pid)
                        .append(" process=").append(info.processName)
                        .append(" pss_kb=").append(info.pss)
                        .append(" rss_kb=").append(info.rss)
                        .append("\n description=").append(info.description ?: "(none)")
                        .append('\n')
                    // This stream is supplied by Android's crash reporter and is
                    // independent of the in-process signal handler and app log.
                    val trace = info.traceInputStream
                    if (trace != null) {
                        append("--- native exit trace #").append(index + 1).append(" ---\n")
                        trace.use { input ->
                            val buffer = ByteArray(8192)
                            var remaining = 256 * 1024
                            while (remaining > 0) {
                                val count = input.read(buffer, 0, minOf(buffer.size, remaining))
                                if (count <= 0) break
                                append(String(buffer, 0, count, Charsets.UTF_8))
                                remaining -= count
                            }
                            append("\n--- end native exit trace ---\n")
                        }
                    } else {
                        append("No Android tombstone trace stream was provided.\n")
                    }
                }
            })
        } catch (e: Exception) {
            try { output.writeText("Could not read Android process exit information: " + e) } catch (_: Exception) { }
        }
    }

    private fun appendLocalLog(message: String) {
        try {
            File(filesDir, "moh-runtime.log").appendText(
                java.text.SimpleDateFormat("yyyy-MM-dd HH:mm:ss.SSS", java.util.Locale.US).format(java.util.Date()) +
                    " " + message + "\n"
            )
        } catch (_: Exception) { }
    }

    private fun shareDiagnostics() {
        val logFile = File(filesDir, "moh-runtime.log")
        val marker = File(filesDir, "moh-crash.marker")
        val previousLogFile = File(filesDir, "moh-runtime-previous.log")
        val previousMarker = File(filesDir, "moh-crash-previous.marker")
        val report = buildString {
            append("Medal of Honor: European Assault - Android diagnostic report\n")
            append("App version: 0.2.0-android-game-code-linked\n")
            append("Current session crash marker present: ").append(marker.exists()).append("\n")
            append("Previous session crash marker preserved: ").append(previousMarker.exists()).append("\n\n")
            append("Runtime status: captured from local files; native runtime intentionally not queried.\n")
            val crashReportFile = File(filesDir, "moh-crash-report.log")
            if (crashReportFile.isFile) {
                append("\n\nDEDICATED NATIVE CRASH REPORT (written directly by signal handler):\n")
                try {
                    append(crashReportFile.readText().take(64 * 1024))
                    append("\n")
                } catch (e: Exception) {
                    append("Could not read dedicated native crash report: ").append(e.message).append('\n')
                }
            } else {
                append("\nDedicated native crash report not present.\n")
            }
            val exitInfoFile = File(filesDir, "moh-exit-info-previous.txt")
            if (exitInfoFile.isFile) {
                append("\n\nANDROID HISTORICAL PROCESS EXIT INFO / NATIVE TRACE:\n")
                try { append(exitInfoFile.readText().take(256 * 1024)) }
                catch (e: Exception) { append("Could not read Android exit info: ").append(e.message) }
            }
            append("\nRuntime log:\n")
            if (logFile.exists()) {
                try {
                    // Scan the complete log in two streaming passes: the fatal signal
                    // is written after the pre-entry memory snapshot, so a tail-only
                    // read can miss the mappings needed to resolve the crash addresses.
                    val addressPattern = Regex("(?:fault_addr|pc|sp|lr)=0x([0-9a-fA-F]+)")
                    val mapPattern = Regex("^([0-9a-fA-F]+)-([0-9a-fA-F]+)\\s")
                    // The process that crashed is no longer alive when the user
                    // relaunches the app. Its log is moved to previousLogFile in onCreate,
                    // so scan both files; scanning only logFile loses the exact maps needed
                    // to symbolize the previous session's PC and fault address.
                    val diagnosticLogs = listOf(
                        logFile to "current session",
                        previousLogFile to "previous session"
                    ).filter { it.first.isFile }

                    val crashAddresses = mutableSetOf<ULong>()
                    for ((sourceFile, _) in diagnosticLogs) {
                        java.io.RandomAccessFile(sourceFile, "r").use { input ->
                            while (true) {
                                val line = input.readLine() ?: break
                                if (line.contains("FATAL NATIVE SIGNAL:")) {
                                    addressPattern.findAll(line).forEach { match ->
                                        match.groupValues[1].toULongOrNull(16)?.let(crashAddresses::add)
                                    }
                                }
                            }
                        }
                    }

                    val selectedMaps = sortedSetOf<String>()
                    val snapshotMaps = linkedSetOf<String>()
                    for ((sourceFile, sourceLabel) in diagnosticLogs) {
                        var inMemorySnapshot = false
                        java.io.RandomAccessFile(sourceFile, "r").use { input ->
                            while (true) {
                                val line = input.readLine() ?: break
                                when (line.trim()) {
                                    "CRASH MAP SNAPSHOT BEGIN",
                                    "PRE-ENTRY MAP SNAPSHOT BEGIN" -> inMemorySnapshot = true
                                    "CRASH MAP SNAPSHOT END",
                                    "PRE-ENTRY MAP SNAPSHOT END" -> inMemorySnapshot = false
                                    else -> if (inMemorySnapshot) {
                                        val trimmed = line.trimStart()
                                        val match = mapPattern.find(trimmed)
                                        if (match != null) {
                                            val display = "[$sourceLabel] $trimmed"
                                            snapshotMaps.add(display)
                                            val mapStart = match.groupValues[1].toULongOrNull(16)
                                            val mapEnd = match.groupValues[2].toULongOrNull(16)
                                            if (mapStart != null && mapEnd != null &&
                                                crashAddresses.any { it >= mapStart && it < mapEnd }) {
                                                selectedMaps.add(display)
                                            }
                                        }
                                    }
                                }
                            }
                        }
                    }

                    // Keep the ordinary diagnostic tail bounded for Android Binder,
                    // then append matching mappings even when they precede that tail.
                    val maxLogBytes = 48 * 1024L
                    val length = logFile.length()
                    val startOffset = (length - maxLogBytes).coerceAtLeast(0L)
                    val tail = java.io.RandomAccessFile(logFile, "r").use { input ->
                        input.seek(startOffset)
                        val bytes = ByteArray((length - startOffset).toInt())
                        input.readFully(bytes)
                        String(bytes, Charsets.UTF_8)
                    }
                    if (startOffset > 0) append("[Earlier log content omitted; showing last 48 KiB.]\n")
                    tail.lineSequence()
                        .filter { line ->
                            val trimmed = line.trim()
                            !mapPattern.containsMatchIn(trimmed) &&
                                trimmed != "CRASH MAP SNAPSHOT BEGIN" &&
                                trimmed != "CRASH MAP SNAPSHOT END"
                        }
                        .forEach { append(it).append('\n') }

                    append("\nRelevant crash memory mappings (current and previous session):\n")
                    if (selectedMaps.isEmpty()) {
                        append("No mapping contained fault_addr, PC, SP or LR.\n")
                    } else {
                        selectedMaps.forEach { append(it).append('\n') }
                    }
                    append("\nComplete crash/pre-entry memory map snapshots (first 24 KiB):\n")
                    if (snapshotMaps.isEmpty()) {
                        append("No crash or pre-entry memory map snapshot was recorded in either session.\n")
                    } else {
                        var snapshotBytes = 0
                        for (mapping in snapshotMaps) {
                            val lineBytes = mapping.toByteArray(Charsets.UTF_8).size + 1
                            if (snapshotBytes + lineBytes > 24 * 1024) {
                                append("[Remaining memory map entries omitted to keep the diagnostic report bounded.]\n")
                                break
                            }
                            append(mapping).append('\n')
                            snapshotBytes += lineBytes
                        }
                    }
                } catch (e: Exception) {
                    append("Could not read runtime log: ").append(e.message)
                }
            }
            if (marker.exists()) {
                try { append("\n\nCurrent session crash marker:\n").append(marker.readText().take(1024)) }
                catch (e: Exception) { append("\nCurrent crash marker could not be read: ").append(e.message) }
            }
            if (previousLogFile.isFile) {
                append("\n\nPREVIOUS SESSION LOG (preserved after crash):\n")
                try {
                    val oldText = previousLogFile.readText()
                    if (oldText.length > 48 * 1024) append("[Earlier previous-session log content omitted.]\n")
                    append(oldText.takeLast(48 * 1024))
                } catch (e: Exception) {
                    append("Could not read previous session log: ").append(e.message)
                }
            }
            if (previousMarker.exists()) {
                try { append("\n\nPrevious session crash marker:\n").append(previousMarker.readText().take(1024)) }
                catch (e: Exception) { append("\nPrevious crash marker could not be read: ").append(e.message) }
            }
        }
        val send = Intent(Intent.ACTION_SEND).apply {
            type = "text/plain"
            putExtra(Intent.EXTRA_SUBJECT, "Medal of Honor Android - crash diagnostics")
            putExtra(Intent.EXTRA_TEXT, report)
        }
        try {
            startActivity(Intent.createChooser(send, "Compartilhar diagnóstico"))
        } catch (e: Throwable) {
            appendLocalLog("Diagnostics share failed: " + android.util.Log.getStackTraceString(e))
            Toast.makeText(this, "Não foi possível abrir o compartilhamento: ${e.message}", Toast.LENGTH_LONG).show()
        }
    }

    // Shares the FULL diagnostic logs as a ZIP file. The text share above is
    // capped at the last 48 KiB for Android Binder, which hides the early boot
    // lines; the ZIP streams the complete files instead, so nothing is cut.
    // The ZIP is written to cacheDir/shared-logs (the only path the
    // FileProvider exposes) and sent with ACTION_SEND + a content URI — never
    // through the clipboard, which is what truncated the shared text.
    private fun shareDiagnosticsZip() {
        val stamp = java.text.SimpleDateFormat("yyyyMMdd-HHmmss", java.util.Locale.US)
            .format(java.util.Date())
        val zipName = "moh-android-log-$stamp.zip"
        val shareDir = File(cacheDir, "shared-logs").apply { mkdirs() }
        // Drop stale ZIPs so the shared directory never accumulates old logs.
        shareDir.listFiles()?.forEach { if (it.name.endsWith(".zip")) it.delete() }
        val zipFile = File(shareDir, zipName)
        try {
            val header = buildString {
                append("Medal of Honor: European Assault - Android diagnostic report\n")
                append("App version: 0.2.0-android-game-code-linked\n")
                append("Log ZIP generated: ")
                    .append(java.text.SimpleDateFormat("yyyy-MM-dd HH:mm:ss", java.util.Locale.US)
                        .format(java.util.Date())).append("\n")
                append("Current session crash marker present: ")
                    .append(File(filesDir, "moh-crash.marker").exists()).append("\n")
                append("Previous session crash marker preserved: ")
                    .append(File(filesDir, "moh-crash-previous.marker").exists()).append("\n\n")
                append("Runtime status: captured from local files; native runtime intentionally not queried.\n")
                append("Contents: the FULL runtime logs (no 48 KiB truncation), the dedicated\n")
                append("native crash report, and the Android exit info, when present.\n")
            }
            ZipOutputStream(BufferedOutputStream(FileOutputStream(zipFile))).use { zip ->
                zip.putNextEntry(ZipEntry("diagnostic-report.txt"))
                zip.write(header.toByteArray(Charsets.UTF_8))
                zip.closeEntry()
                addFileToZip(zip, File(filesDir, "moh-runtime.log"), "moh-runtime.log")
                addFileToZip(zip, File(filesDir, "moh-runtime-previous.log"), "moh-runtime-previous.log")
                addFileToZip(zip, File(filesDir, "moh-crash-report.log"), "moh-crash-report.log")
                addFileToZip(zip, File(filesDir, "moh-exit-info-previous.txt"), "moh-exit-info-previous.txt")
                addFileToZip(zip, File(filesDir, "moh-crash.marker"), "moh-crash.marker")
                addFileToZip(zip, File(filesDir, "moh-crash-previous.marker"), "moh-crash-previous.marker")
            }
        } catch (e: Exception) {
            appendLocalLog("Diagnostics ZIP share failed to build: " + android.util.Log.getStackTraceString(e))
            Toast.makeText(this, "Não foi possível criar o ZIP de logs: ${e.message}", Toast.LENGTH_LONG).show()
            return
        }
        // The debug build appends ".debug" to the application ID, so the
        // provider authority must come from packageName, not a literal.
        val uri = try {
            FileProvider.getUriForFile(this, "$packageName.fileprovider", zipFile)
        } catch (e: Exception) {
            appendLocalLog("Diagnostics ZIP share failed to resolve URI: " + android.util.Log.getStackTraceString(e))
            Toast.makeText(this, "Não foi possível compartilhar o ZIP de logs: ${e.message}", Toast.LENGTH_LONG).show()
            return
        }
        val send = Intent(Intent.ACTION_SEND).apply {
            type = "application/zip"
            putExtra(Intent.EXTRA_SUBJECT, "Medal of Honor Android - logs ($zipName)")
            putExtra(Intent.EXTRA_STREAM, uri)
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        }
        try {
            startActivity(Intent.createChooser(send, "Compartilhar log (ZIP)"))
            appendLocalLog("Diagnostics: shared log ZIP $zipName (${zipFile.length()} bytes)")
        } catch (e: Throwable) {
            appendLocalLog("Diagnostics ZIP share failed: " + android.util.Log.getStackTraceString(e))
            Toast.makeText(this, "Não foi possível abrir o compartilhamento: ${e.message}", Toast.LENGTH_LONG).show()
        }
    }

    private fun addFileToZip(zip: ZipOutputStream, file: File, entryName: String) {
        if (!file.isFile) return
        zip.putNextEntry(ZipEntry(entryName))
        FileInputStream(file).use { input ->
            val buffer = ByteArray(8192)
            while (true) {
                val count = input.read(buffer)
                if (count <= 0) break
                zip.write(buffer, 0, count)
            }
        }
        zip.closeEntry()
    }

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        if (GamepadInput.handleKey(padState, event)) { forwardMergedPad(); return true }
        return super.onKeyDown(keyCode, event)
    }
    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean {
        if (GamepadInput.handleKey(padState, event)) { forwardMergedPad(); return true }
        return super.onKeyUp(keyCode, event)
    }
    override fun onGenericMotionEvent(event: MotionEvent): Boolean {
        if (GamepadInput.handleMotion(padState, event)) { forwardMergedPad(); return true }
        return super.onGenericMotionEvent(event)
    }

    override fun onNewIntent(intent: Intent?) {
        super.onNewIntent(intent)
        setIntent(intent)
        if (intent?.action == GameService.ACTION_STOP_GAME) {
            appendLocalLog("Background: stop requested from notification; stopping game")
            nativeStop()
            stopBackgroundService()
            finish()
        }
    }

    private fun startBackgroundService() {
        try {
            val svc = Intent(this, GameService::class.java)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                startForegroundService(svc)
            } else {
                startService(svc)
            }
            appendLocalLog("Background: game service start requested")
        } catch (e: Exception) {
            appendLocalLog("Background: game service failed to start ($e); game continues in foreground only")
        }
    }

    private fun stopBackgroundService() {
        try {
            stopService(Intent(this, GameService::class.java))
        } catch (_: Exception) {
        }
    }

    override fun onPause() {
        autopilot?.stop(); autopilot = null
        touchControls.releaseAll()
        touchState.clear(); padState.clear(); autoState.clear()
        forwardMergedPad()
        super.onPause()
    }

    override fun surfaceCreated(holder: SurfaceHolder) { nativeStart(holder.surface) }
    // A surface change (rotation, or return from background) reattaches
    // the new surface; the guest keeps running. The old behaviour
    // (nativeStop + nativeStart) killed the game on every rotation.
    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        nativeStart(holder.surface)
    }
    // Surface gone (app backgrounded): only detach the surface. The
    // render thread and the guest keep running; presenting resumes on
    // the next nativeStart. nativeStop() here is what used to kill the
    // game whenever the app left the foreground.
    override fun surfaceDestroyed(holder: SurfaceHolder) { nativeSurfaceLost() }

    override fun onDestroy() {
        try {
            (getSystemService(INPUT_SERVICE) as InputManager)
                .unregisterInputDeviceListener(deviceListener)
        } catch (_: Exception) { }
        handler.removeCallbacks(refreshStatus)
        nativeStop()
        nativeShutdown()
        stopBackgroundService()
        super.onDestroy()
    }
}
