local t = require("./types")
local literal = require("./literal")

local schema = {}

--[=[
	Parse and validate a union schema against an input value.
	Branches are attempted in declaration order, and parsing stops at the first
	successful branch. If no branch matches, a generic union failure is returned.
	@param s Schema instance whose union branches are being evaluated.
	@param object Runtime value tested against each union branch.
	@return Whether parsing succeeded and either parsed value or error message.
]=]
local function parseAny(s: t.Schema<any>, object: any): (boolean, any | string)
	return true, object
end

local function validateAny<any>(s: t.Schema<any>, object: t.anyNotNil<>): boolean
	-- TODO: More lightweight, to avoid object construction
	return (parseAny(s, object))
end

function schema.any<T>(): t.Schema<any>
	return {
		_type = {
			inhabits = nil :: any,
			type = "union",
		},
		validate = validateAny,
		parse = parseAny,
	}
end

return table.freeze(schema)
