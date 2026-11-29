local argparse = require("@eryx/argparse")
local fs = require("@eryx/fs")
local vfs = require("@eryx/vfs")

local parser = argparse.Parser.new("eryx compile", "Bundle files into a standalone executable")
parser:addPositional("root", "string", nil, true, "Project root directory")
parser:addPositional("output", "string", nil, true, "Output executable path")
parser:addPositional("entrypoint", "string", nil, true, "Entrypoint script (relative to root)")
parser:addOption("source-exe", "s", "string", nil, false, "Source executable to clone (default: current)")

local args = parser:parse()

-- Collect all files under root
local files: { string } = {}
local function walk(dir: string)
	for _, entry in fs.listDir(dir) do
		local full = fs.path.join(dir, entry)
		if fs.isDirectory(full) then
			walk(full)
		elseif fs.isFile(full) then
			table.insert(files, full)
		end
	end
end
walk(args.root)

local options: vfs.BuildOptions = {
	outputExe = args.output,
	root = args.root,
	entrypoint = args.entrypoint,
	files = files,
	sourceExe = args["source-exe"],
}

vfs.build(options)
print(`Bundle written to: {args.output}`)
