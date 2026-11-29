local exception = require("@eryx/exception")
local os = require("@eryx/os")
local test = require("@eryx/test")

local suite = test.Suite.new("exception")

suite:test("new creates a user exception", function()
	local err = exception.new("made by hand")

	test.expect(typeof(err)):toBe("Exception")
	test.expect(err.type):toBe("user")
	test.expect(err.message):toBe("made by hand")
	test.expect(err.data):toBeNil()
	test.expect(err.parent):toBeNil()
	test.expect(#err.traceback):toBe(0)
end)

suite:test("new stores parent exception snapshots", function()
	local parent = exception.new("parent error")
	local child = exception.new("child error", parent)

	test.expect(child.message):toBe("child error")
	test.expect(child.parent):toNotBeNil()

	local snapshot = child.parent :: exception.Exception
	test.expect(snapshot.type):toBe("user")
	test.expect(snapshot.message):toBe("parent error")
	test.expect(#snapshot.traceback):toBe(0)
end)

suite:test("new requires a string message", function()
	test.expect(function()
		exception.new(123 :: any)
	end):toError()
end)

suite:test("format renders exception messages and types", function()
	local err = exception.new("formatted message")
	local text = exception.format(err)

	test.expect(text):toContain("user")
	test.expect(text):toContain("formatted message")
end)

suite:test("format can include ANSI styling", function()
	local err = exception.new("colored message")
	local text = exception.format(err, true)

	test.expect(text):toContain("\27[")
	test.expect(text):toContain("colored message")
end)

suite:test("format requires an exception", function()
	test.expect(function()
		exception.format("not an exception" :: any)
	end):toError()
end)

suite:test("isInterrupt only matches interrupt exceptions", function()
	local userErr = exception.new("not an interrupt")
	local ok, exitErr = exception.catch(function()
		os.exit(9)
	end, {})

	test.expect(ok):toBeFalse()
	test.expect(exception.isInterrupt(userErr)):toBeFalse()
	test.expect(exception.isInterrupt(exitErr)):toBeFalse()
	test.expect(exception.isInterrupt("interrupt" :: any)):toBeFalse()
	test.expect(exception.isInterrupt(nil)):toBeFalse()
end)

suite:test("catch returns true and forwards successful results", function()
	local ok, sum, label = exception.catch(function(a: number, b: number)
		return a + b, "done"
	end, nil, 2, 3)

	test.expect(ok):toBeTrue()
	test.expect(sum):toBe(5)
	test.expect(label):toBe("done")
end)

suite:test("catch uses the default blacklist when blacklist is nil", function()
	local ok, err = exception.catch(function()
		error("default catch")
	end)

	test.expect(ok):toBeFalse()
	test.expect(typeof(err)):toBe("Exception")

	local caught = err :: exception.Exception
	test.expect(caught.type):toBe("thrown")
	test.expect(caught.message):toMatch("default catch")
end)

suite:test("catch preserves structured thrown data", function()
	local payload = { message = "structured failure", code = 418 }
	local ok, err = exception.catch(function()
		error(payload)
	end)

	test.expect(ok):toBeFalse()
	test.expect(typeof(err)):toBe("Exception")

	local caught = err :: exception.Exception
	test.expect(caught.type):toBe("thrown")
	test.expect(caught.message):toBe("structured failure")
	test.expect(caught.data):toBe(payload)
	test.expect((caught.data :: any).code):toBe(418)
end)

suite:test("catch populates traceback frames", function()
	local function failInside()
		error("traceback shape")
	end

	local ok, err = exception.catch(function()
		failInside()
	end)

	test.expect(ok):toBeFalse()
	test.expect(typeof(err)):toBe("Exception")

	local caught = err :: exception.Exception
	test.expect(#caught.traceback):toBeGreaterThan(0)

	local frame = caught.traceback[1]
	test.expect(type(frame.source)):toBe("string")
	test.expect(type(frame.shortSrc)):toBe("string")
	test.expect(type(frame.line)):toBe("number")
	test.expect(type(frame.functionName)):toBe("string")
end)

suite:test("catch catches all exception types with an empty blacklist", function()
	local ok, err = exception.catch(function()
		os.exit(7)
	end, {})

	test.expect(ok):toBeFalse()
	test.expect(typeof(err)):toBe("Exception")

	local caught = err :: exception.Exception
	test.expect(caught.type):toBe("system exit")
	test.expect(caught.message):toBe("os.exit()")
end)

suite:test("catch rethrows exception types listed in the blacklist", function()
	local ok, err = pcall(function()
		return exception.catch(function()
			error(exception.new("blacklisted user error"))
		end, { "thrown" })
	end)

	test.expect(ok):toBeFalse()
	test.expect(typeof(err)):toBe("Exception")

	local caught = err :: exception.Exception
	test.expect(caught.type):toBe("thrown")
	test.expect(caught.message):toBe("blacklisted user error")
end)

suite:test("catch only rethrows matching blacklist entries", function()
	local ok, err = exception.catch(function()
		error(exception.new("not blacklisted"))
	end, { "system exit" })

	test.expect(ok):toBeFalse()
	test.expect(typeof(err)):toBe("Exception")

	local caught = err :: exception.Exception
	test.expect(caught.type):toBe("thrown")
	test.expect(caught.message):toBe("not blacklisted")
end)

suite:test("catch keeps outer blacklists across nested catches", function()
	local ok, err = pcall(function()
		exception.catch(function()
			local innerOk, innerErr = exception.catch(function()
				error(exception.new("inner"))
			end, {})

			test.expect(innerOk):toBeFalse()
			test.expect(typeof(innerErr)):toBe("Exception")

			error("outer")
		end, { "thrown" })
	end)

	test.expect(ok):toBeFalse()
	test.expect(typeof(err)):toBe("Exception")

	local caught = err :: exception.Exception
	test.expect(caught.type):toBe("thrown")
	test.expect(caught.message):toMatch("outer")
end)

suite:test("catch validates blacklist entries", function()
	test.expect(function()
		exception.catch(function() end, { "runtime", 123 :: any })
	end):toError("blacklist")
end)

return suite
