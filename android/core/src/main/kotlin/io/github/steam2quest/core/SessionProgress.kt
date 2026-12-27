// SPDX-License-Identifier: GPL-3.0-or-later
package io.github.steam2quest.core

import java.nio.file.Files
import java.nio.file.Path

/**
 * How far a session got: the steps from the guest to SteamVR's frames on the
 * headset, each done, failed or not reached yet. The session script writes
 * them to logs/progress.txt, a line `<step> <state>` each time one changes
 * (the last line for a step counts). The headset panel shows them in one
 * row over the log, so that one look at it says where a session stopped.
 */
object SessionProgress {
    enum class State { WAITING, DONE, FAILED, SKIPPED }

    data class Step(val id: String, val state: State)

    const val FILE_NAME = "progress.txt"

    /** A SteamVR session's steps, in order. */
    val STEAMVR = listOf("bridge", "gpu", "steamvr", "driver", "compositor", "layer", "frames")

    /** With the test picture in place of SteamVR (S2Q_TEST_PICTURE=1). */
    val PICTURE = listOf("bridge", "picture", "frames")

    /** The steps in [text], a progress file; [frames] is what the headset saw. */
    fun parse(text: String, frames: State): List<Step> {
        val states = HashMap<String, State>()
        for (line in text.split('\n')) {
            val words = line.trim().split(' ')
            if (words.size < 2 || words[0].isEmpty()) continue
            states[words[0]] = when (words[1]) {
                "ok" -> State.DONE
                "failed", "ended" -> State.FAILED
                "skipped" -> State.SKIPPED
                else -> State.WAITING
            }
        }
        val steps = if ("picture" in states) PICTURE else STEAMVR
        return steps.map { id -> Step(id, if (id == "frames") frames else states[id] ?: State.WAITING) }
    }

    /** The steps in the progress file at [path]; none read yet if it can't be read. */
    fun read(path: Path, frames: State): List<Step> {
        val text = try {
            String(Files.readAllBytes(path), Charsets.UTF_8)
        } catch (e: Exception) {
            ""
        }
        return parse(text, frames)
    }
}
