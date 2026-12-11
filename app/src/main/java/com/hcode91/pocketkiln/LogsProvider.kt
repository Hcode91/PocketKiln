package com.hcode91.pocketkiln

import androidx.core.content.FileProvider

/** Shares log files (authority "<package>.logs"). Its own class, as the Godot library declares androidx's FileProvider itself. */
class LogsProvider : FileProvider()
