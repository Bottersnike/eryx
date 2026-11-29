local argparse = require("@eryx/argparse")
local fs = require("@eryx/fs")
local fsWatch = require("@eryx/fs_watch")
local luau = require("@eryx/luau/analysis")
local os = require("@eryx/os")
local stdio = require("@eryx/stdio")
local task = require("@eryx/task")

local parser = argparse.Parser.new("eryx check", "Type-check + lint Luau files")
parser:addPositional("path", "string", nil, true, "File or directory to test")
parser:addOption("defs", "d", "string", nil, false, "Definition file (.d.luau); can be passed multiple times", {
	multiple = true,
})
parser:addOption(
	"exclude",
	"e",
	"string",
	nil,
	false,
	"Directory or file name to exclude; can be passed multiple times",
	{
		multiple = true,
	}
)
parser:addFlag("watch", "w", "Watch for changes and re-check changed files")

local args = parser:parse()
local path = fs.path.canonicalize(args.path)
local TABSTOP = 4

local COLOR: boolean
do
	if os.getenv("NO_COLOR") then
		COLOR = false
	elseif os.getenv("FORCE_COLOR") then
		COLOR = true
	else
		local tty = stdio.isatty()
		COLOR = tty.stdout or tty.stderr
	end
end

local function ansi(code: string, s: string): string
	if not COLOR then
		return s
	end
	return `\27[{code}m{s}\27[0m`
end

local function red(s: string): string
	return ansi("31", s)
end

local function yellow(s: string): string
	return ansi("33", s)
end

local function green(s: string): string
	return ansi("32", s)
end

local function cyan(s: string): string
	return ansi("36", s)
end

local function bold(s: string): string
	return ansi("1", s)
end

local function dim(s: string): string
	return ansi("2", s)
end

local function readFile(filePath: string): string
	return fs.openSync(filePath):readSync()
end

local function loadDefinitions(definitionPaths: { string }?): { luau.DefinitionSource }
	local definitions: { luau.DefinitionSource } = {}
	if not definitionPaths then
		return definitions
	end

	for _, rawPath in definitionPaths do
		local definitionPath = fs.path.canonicalize(rawPath)
		table.insert(definitions, {
			name = definitionPath,
			source = readFile(definitionPath),
		})
	end

	return definitions
end

local function splitLines(source: string): { string }
	local lines = {}
	for line in (source .. "\n"):gmatch("([^\n]*)\n") do
		table.insert(lines, line)
	end
	if #lines == 0 then
		table.insert(lines, "")
	end
	return lines
end

local function digits(n: number)
	local d = 1
	while n >= 10 do
		d = d + 1
		n = math.floor(n / 10)
	end
	return d
end

local function clamp(n: number, lo: number, hi: number)
	return math.max(lo, math.min(hi, n))
end

local function spaces(count: number)
	return string.rep(" ", math.max(0, count))
end

local function tildes(count: number)
	return string.rep("~", math.max(0, count))
end

local function expandTabs(lineText: string): string
	local out: { string } = {}
	local visualColumn = 1
	for i = 1, #lineText do
		local ch = string.sub(lineText, i, i)
		if ch == "\t" then
			local spacesToAdd = TABSTOP - ((visualColumn - 1) % TABSTOP)
			table.insert(out, string.rep(" ", spacesToAdd))
			visualColumn = visualColumn + spacesToAdd
		else
			table.insert(out, ch)
			visualColumn = visualColumn + 1
		end
	end
	return table.concat(out)
end

local function sourceColumnToVisual(lineText: string, sourceColumn: number): number
	local target = math.max(1, sourceColumn)
	local visualColumn = 1
	local sourceIndex = 1
	while sourceIndex < target and sourceIndex <= #lineText do
		local ch = string.sub(lineText, sourceIndex, sourceIndex)
		if ch == "\t" then
			visualColumn = visualColumn + (TABSTOP - ((visualColumn - 1) % TABSTOP))
		else
			visualColumn = visualColumn + 1
		end
		sourceIndex = sourceIndex + 1
	end
	return visualColumn
end

type FlatLocation = {
	beginline: number,
	begincolumn: number,
	endline: number,
	endcolumn: number,
}
type NestedLocation = {
	start: {
		line: number,
		column: number,
	},
	["end"]: {
		line: number,
		column: number,
	},
}
type Location = FlatLocation | NestedLocation

local function locationField(
	loc: Location,
	flatKey: keyof<FlatLocation>,
	pointKey: keyof<NestedLocation>,
	coordKey: keyof<index<NestedLocation, keyof<NestedLocation>>>
): number?
	local flatValue = loc[flatKey]
	if type(flatValue) == "number" then
		return flatValue
	end

	local point = loc[pointKey]
	if type(point) == "table" then
		local nestedValue = point[coordKey]
		if type(nestedValue) == "number" then
			return nestedValue
		end
	end

	return nil
end

local function normalizedLocation(loc: Location): FlatLocation
	local beginline = locationField(loc, "beginline", "start", "line")
	local begincolumn = locationField(loc, "begincolumn", "start", "column")
	local endline = locationField(loc, "endline", "end", "line")
	local endcolumn = locationField(loc, "endcolumn", "end", "column")

	if not beginline or not begincolumn or not endline or not endcolumn then
		error("diagnostic location is missing expected coordinates")
	end

	return {
		beginline = beginline,
		begincolumn = begincolumn,
		endline = endline,
		endcolumn = endcolumn,
	}
end

local function makeUnderline(lineText: string, lineNo: number, loc: Location)
	local normalized = normalizedLocation(loc)
	local startLine = normalized.beginline
	local endLine = normalized.endline
	local startCol = normalized.begincolumn
	local endCol = normalized.endcolumn
	local expanded = expandTabs(lineText)
	local lineLen = #expanded

	local fromCol = 1
	local toCol = lineLen + 1

	if startLine == endLine then
		fromCol = clamp(sourceColumnToVisual(lineText, startCol), 1, lineLen + 1)
		toCol = clamp(sourceColumnToVisual(lineText, endCol), 1, lineLen + 1)
		if toCol <= fromCol then
			toCol = fromCol + 1
		end
	elseif lineNo == startLine then
		fromCol = clamp(sourceColumnToVisual(lineText, startCol), 1, lineLen + 1)
		toCol = lineLen + 1
	elseif lineNo == endLine then
		fromCol = 1
		toCol = clamp(sourceColumnToVisual(lineText, endCol), 1, lineLen + 1)
		if toCol <= fromCol then
			toCol = fromCol + 1
		end
	else
		fromCol = 1
		toCol = lineLen + 1
	end

	local waveCount = math.max(1, toCol - fromCol - 1)
	return spaces(fromCol - 1) .. "^" .. tildes(waveCount)
end

local function severityStyle(severity: string, text: string): string
	if severity == "error" then
		return red(text)
	end
	if severity == "warning" then
		return yellow(text)
	end
	return text
end

local function writeDiagnostic(message: string, severity: string)
	if severity == "error" then
		stdio.writeerr(message)
	else
		stdio.write(message)
	end
end

local function printDiagnosticFrame(filePath: string, sourceLines: { string }, d: Diagnostic)
	local loc = normalizedLocation(d.location)
	local startLine = clamp(loc.beginline, 1, #sourceLines)
	local endLine = clamp(loc.endline, startLine, #sourceLines)
	local contextStart = clamp(startLine - 1, 1, #sourceLines)
	local contextEnd = clamp(endLine + 1, 1, #sourceLines)
	local width = digits(contextEnd)
	local codePart = ""
	if d.code then
		codePart = "[" .. tostring(d.code) .. "]"
	end

	writeDiagnostic(
		"\n"
			.. bold(cyan(filePath))
			.. ":"
			.. tostring(loc.beginline)
			.. ":"
			.. tostring(loc.begincolumn)
			.. ": "
			.. severityStyle(d.severity, bold(d.severity))
			.. codePart
			.. ": "
			.. bold(d.message)
			.. "\n",
		d.severity
	)
	writeDiagnostic(dim(spaces(width) .. " |\n"), d.severity)
	for lineNo = contextStart, contextEnd do
		local rawText = sourceLines[lineNo] or ""
		local text = expandTabs(rawText)
		local lineLabel = string.format("%" .. tostring(width) .. "d", lineNo)
		writeDiagnostic(dim(lineLabel .. " | ") .. text .. "\n", d.severity)
		if lineNo >= startLine and lineNo <= endLine then
			local underline = makeUnderline(rawText, lineNo, loc)
			writeDiagnostic(dim(spaces(width) .. " | ") .. severityStyle(d.severity, underline) .. "\n", d.severity)
		end
	end
end

type Diagnostic = {
	severity: string,
	kind: string,
	code: string,
	message: string,
	location: luau.Location,
	moduleName: string?,
}

local function collectDiagnostics(result: luau.CheckResult): { Diagnostic }
	local out: { Diagnostic } = {}

	for _, e in result.errors do
		table.insert(out, {
			severity = "error",
			kind = tostring(e.category),
			code = tostring(e.category),
			message = e.message,
			location = e.location,
			moduleName = e.moduleName,
		})
	end

	if result.lints and result.lints.all then
		for _, l in result.lints.all do
			table.insert(out, {
				severity = l.severity,
				kind = "Lint",
				code = l.name,
				message = l.message,
				location = l.location,
			})
		end
	end

	table.sort(out, function(a: Diagnostic, b: Diagnostic)
		local aLoc = normalizedLocation(a.location)
		local bLoc = normalizedLocation(b.location)
		if aLoc.beginline ~= bLoc.beginline then
			return aLoc.beginline < bLoc.beginline
		end
		if aLoc.begincolumn ~= bLoc.begincolumn then
			return aLoc.begincolumn < bLoc.begincolumn
		end
		return a.message < b.message
	end)

	return out
end

local definitions: { luau.DefinitionSource } = {}
local definitionPaths: { [string]: boolean } = {}
local excludedPatterns: { string } = args.exclude or {}

local function reloadDefinitions()
	definitions = loadDefinitions(args.defs)
	table.clear(definitionPaths)
	for _, rawPath in args.defs or {} do
		definitionPaths[rawPath] = true
		definitionPaths[fs.path.canonicalize(rawPath)] = true
	end
end

reloadDefinitions()

local function createAnalysisWorkspace()
	return luau.createWorkspace({
		mode = "strict",
		solver = "new",
		definitions = definitions,
	})
end

local function checkFile(workspace: luau.AnalysisWorkspace, filePath: string, accumulateNested: boolean)
	local source = readFile(filePath)
	local sourceCache: { [string]: { string } } = {
		[filePath] = splitLines(source),
	}
	local _start = os.clock()
	local result = workspace:checkFile(filePath, {
		accumulateNested = accumulateNested,
	})
	local diagnostics = collectDiagnostics(result)
	local elapsed = string.format("%.2fms", (os.clock() - _start) * 1000)

	local hasErrors = false
	local warningCount = 0
	local errorCount = 0

	stdio.write(bold(cyan(`\n> {filePath}\n`)))
	stdio.write(dim(`  checked in {elapsed}\n`))

	for _, d in diagnostics do
		local diagnosticPath = d.moduleName or filePath
		local lines = sourceCache[diagnosticPath]
		if not lines then
			local ok, loaded = pcall(readFile, diagnosticPath)
			if ok then
				lines = splitLines(loaded)
			else
				lines = sourceCache[filePath]
			end
			sourceCache[diagnosticPath] = lines
		end

		if d.severity == "error" then
			hasErrors = true
			errorCount = errorCount + 1
		else
			warningCount = warningCount + 1
		end
		printDiagnosticFrame(diagnosticPath, lines, d)
	end

	return {
		filePath = filePath,
		total = #diagnostics,
		hasErrors = hasErrors,
		errors = errorCount,
		warnings = warningCount,
	}
end

local function shouldCheckFile(name: string): boolean
	return name:match("%.luau$") ~= nil or name:match("%.lua$") ~= nil
end

local function isExcludedEntry(name: string): boolean
	for _, pattern in excludedPatterns do
		if pattern ~= "" and string.find(name, pattern, 1, true) ~= nil then
			return true
		end
	end
	return false
end

local function walkFiles(root, out)
	local entries = fs.listDir(root)
	table.sort(entries)
	for _, entry in entries do
		if isExcludedEntry(entry) then
			continue
		end

		local full = fs.path.join(root, entry)
		if fs.isDirectory(full) then
			if entry ~= ".git" then
				walkFiles(full, out)
			end
		elseif fs.isFile(full) and shouldCheckFile(entry) then
			table.insert(out, full)
		end
	end
end

local function canonicalizeExistingCheckFile(filePath: string): string?
	if not shouldCheckFile(filePath) or not fs.exists(filePath) or not fs.isFile(filePath) then
		return nil
	end
	return fs.path.canonicalize(filePath)
end

local function uniqueCheckFiles(files: { string }): { string }
	local out: { string } = {}
	local seen: { [string]: boolean } = {}
	for _, filePath in files do
		local canonical = canonicalizeExistingCheckFile(filePath)
		if canonical and not seen[canonical] and not isExcludedEntry(canonical) then
			seen[canonical] = true
			table.insert(out, canonical)
		end
	end
	table.sort(out)
	return out
end

local function printDirectorySummary(
	fileCount: number,
	filesWithErrors: number,
	totalErrors: number,
	totalWarnings: number
)
	stdio.write(
		"\n"
			.. bold("checked ")
			.. tostring(fileCount)
			.. " file(s), "
			.. severityStyle("error", tostring(totalErrors))
			.. " error(s), "
			.. severityStyle("warning", tostring(totalWarnings))
			.. " warning(s)\n"
	)
	if filesWithErrors > 0 then
		stdio.writeerr(red("failed") .. ": " .. tostring(filesWithErrors) .. " file(s) with errors\n")
		return false
	end
	stdio.write(green("ok") .. "\n")
	return true
end

local function checkFiles(workspace: luau.AnalysisWorkspace, files: { string }, accumulateNested: boolean): boolean
	local checkableFiles = uniqueCheckFiles(files)
	local filesWithErrors = 0
	local totalWarnings = 0
	local totalErrors = 0

	for _, filePath in checkableFiles do
		local result = checkFile(workspace, filePath, accumulateNested)
		totalErrors = totalErrors + result.errors
		totalWarnings = totalWarnings + result.warnings
		if result.hasErrors then
			filesWithErrors = filesWithErrors + 1
		end
	end

	return printDirectorySummary(#checkableFiles, filesWithErrors, totalErrors, totalWarnings)
end

local function checkDirectory(workspace: luau.AnalysisWorkspace, rootPath: string): boolean
	local files = {}
	walkFiles(rootPath, files)
	return checkFiles(workspace, files, false)
end

local function printSingleFileSummary(result): boolean
	stdio.write(
		"\n"
			.. bold("checked 1 file, ")
			.. severityStyle("error", tostring(result.errors))
			.. " error(s), "
			.. severityStyle("warning", tostring(result.warnings))
			.. " warning(s)\n"
	)
	if result.hasErrors then
		stdio.writeerr(red("failed") .. ": type/lint errors found\n")
		return false
	end
	stdio.write(green("ok") .. "\n")
	return true
end

local function checkSingleFile(workspace: luau.AnalysisWorkspace, filePath: string): boolean
	return printSingleFileSummary(checkFile(workspace, filePath, true))
end

local function isConfigFile(filePath: string): boolean
	local name = fs.path.basename(filePath)
	return name == ".luaurc" or name == ".config.luau"
end

local function isDefinitionFile(filePath: string): boolean
	local ok, canonical = pcall(fs.path.canonicalize, filePath)
	if ok and definitionPaths[canonical] then
		return true
	end
	return definitionPaths[filePath] == true
end

local function collectAncestorConfigFiles(startPath: string, out: { string })
	local dir = if fs.isDirectory(startPath) then startPath else fs.path.dirname(startPath)
	local seen: { [string]: boolean } = {}
	while dir ~= "" and not seen[dir] do
		seen[dir] = true

		local luaurc = fs.path.join(dir, ".luaurc")
		if fs.exists(luaurc) then
			table.insert(out, fs.path.canonicalize(luaurc))
		end

		local configLuau = fs.path.join(dir, ".config.luau")
		if fs.exists(configLuau) then
			table.insert(out, fs.path.canonicalize(configLuau))
		end

		local parent = fs.path.dirname(dir)
		if parent == dir then
			break
		end
		dir = parent
	end
end

local function runWatch(rootPath: string, isDirectoryMode: boolean)
	local workspace = createAnalysisWorkspace()
	local watchers: { any } = {}
	local checking = false
	local pending = false
	local pendingFiles: { string }? = nil

	local function mergePendingFiles(files: { string }?)
		if not files then
			pendingFiles = nil
			return
		end
		if not pendingFiles then
			pendingFiles = {}
		end
		assert(pendingFiles)
		for _, filePath in files do
			table.insert(pendingFiles, filePath)
		end
	end

	local function run(reason: string?, files: { string }?)
		if checking then
			pending = true
			mergePendingFiles(files)
			return
		end

		checking = true
		repeat
			local targetFiles = files
			pending = false
			if reason then
				stdio.write(dim("\nwatch: " .. reason .. "\n"))
			end
			if isDirectoryMode then
				if targetFiles then
					checkFiles(workspace, targetFiles, false)
				else
					checkDirectory(workspace, rootPath)
				end
			elseif fs.isFile(rootPath) then
				checkSingleFile(workspace, rootPath)
			else
				stdio.writeerr(yellow("watch") .. ": " .. rootPath .. " does not exist\n")
			end
			files = pendingFiles
			pendingFiles = nil
			reason = "pending change"
		until not pending
		checking = false
	end

	run(nil)
	stdio.write(dim("\nwatching for changes; press Ctrl+C to stop\n"))

	local function handleChangedFullPath(changedFullPath: string, displayPath: string, kind: string)
		if isExcludedEntry(displayPath) then
			return
		end

		local checkable = shouldCheckFile(changedFullPath)
		if isDefinitionFile(changedFullPath) then
			local ok, err = pcall(function()
				reloadDefinitions()
				workspace = createAnalysisWorkspace()
			end)
			if ok then
				run(`definition {kind}: {changedFullPath}`)
			else
				stdio.writeerr(red("definition reload failed") .. ": " .. tostring(err) .. "\n")
			end
		elseif isConfigFile(changedFullPath) then
			workspace:clearConfigCache(true)
			run(`config {kind}: {changedFullPath}`)
		elseif checkable then
			local dirtyFiles = workspace:markDirty(changedFullPath)
			table.insert(dirtyFiles, changedFullPath)
			run(`source {kind}: {changedFullPath}`, dirtyFiles)
		elseif isDirectoryMode and (kind == "create" or kind == "remove" or kind == "rename") then
			run(`tree {kind}: {changedFullPath}`)
		end
	end

	local function handleChanged(changedPath: string, kind: string)
		local changedFullPath = if isDirectoryMode then fs.path.join(rootPath, changedPath) else rootPath
		handleChangedFullPath(changedFullPath, changedPath, kind)
	end

	local watchedExtraFiles: { [string]: boolean } = {}
	local watchedRoot = fs.path.canonicalize(rootPath):gsub("\\", "/"):gsub("/+$", "")
	local function watchExtraFile(filePath: string)
		local ok, canonical = pcall(fs.path.canonicalize, filePath)
		if not ok or watchedExtraFiles[canonical] then
			return
		end
		local normalized = canonical:gsub("\\", "/")
		if
			isDirectoryMode and (normalized == watchedRoot or normalized:sub(1, #watchedRoot + 1) == watchedRoot .. "/")
		then
			return
		end
		watchedExtraFiles[canonical] = true
		local watcher = fsWatch.watchFile(canonical, { debounce = 0.15 })
		watcher.changed:connect(function(kind)
			handleChangedFullPath(canonical, canonical, kind)
		end)
		watcher:ref()
		table.insert(watchers, watcher)
	end

	if isDirectoryMode then
		local watcher = fsWatch.watchDir(rootPath, { recursive = true, debounce = 0.15 })
		watcher.changed:connect(function(filename, kind)
			handleChanged(filename, kind)
		end)
		watcher:ref()
		table.insert(watchers, watcher)
	else
		local watcher = fsWatch.watchFile(rootPath, { debounce = 0.15 })
		watcher.changed:connect(function(kind)
			handleChanged(rootPath, kind)
		end)
		watcher:ref()
		table.insert(watchers, watcher)
	end

	for _, defPath in args.defs or {} do
		watchExtraFile(defPath)
	end

	local configFiles = {}
	collectAncestorConfigFiles(rootPath, configFiles)
	for _, configPath in configFiles do
		watchExtraFile(configPath)
	end

	while task.wait() do
	end
end

if args.watch then
	if fs.isDirectory(path) then
		runWatch(path, true)
	elseif fs.isFile(path) then
		runWatch(path, false)
	else
		error(args.path .. ": not a file or directory")
	end
elseif fs.isDirectory(path) then
	local workspace = createAnalysisWorkspace()
	if not checkDirectory(workspace, path) then
		os.exit(1)
	end
elseif fs.isFile(path) then
	local workspace = createAnalysisWorkspace()
	if not checkSingleFile(workspace, path) then
		os.exit(1)
	end
else
	error(args.path .. ": not a file or directory")
end
