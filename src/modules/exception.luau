local exception = {}

--- A single frame captured in an Exception traceback.
type ExceptionFrame = {
	--- Full source chunk identifier for the frame.
	source: string,
	--- Short display source for diagnostics.
	shortSrc: string,
	--- One-based source line for the frame.
	line: number,
	--- Function name reported for the frame, or a top-level placeholder.
	functionName: string,
}

--- Built-in exception category names.
export type ExceptionType = "runtime" | "assert" | "thrown" | "syntax" | "require" | "user" | "interrupt" | "system exit"

--- Structured error object produced by the Eryx runtime.
export type Exception = {
	--- Human-readable error message.
	message: string,
	--- Original thrown value when an error was coerced into an Exception.
	data: any?,
	--- Exception category.
	type: ExceptionType,
	--- Captured traceback frames, most recent first.
	traceback: { ExceptionFrame },
	--- Parent exception snapshot when this Exception wraps another failure.
	parent: Exception?,
}

--- Creates a user Exception.
--- @param message Human-readable error message.
--- @param parent Optional parent Exception when wrapping or rethrowing another failure.
--- @return A new Exception value. Throw it with `error(exception.new(...))`.
function exception.new(message: string, parent: Exception?): Exception
	return nil :: any
end

--- Formats an Exception as a diagnostic string.
--- @param error Exception to format.
--- @param useAnsi Include ANSI color/style escape sequences when true.
--- @return Human-readable exception text with traceback information.
function exception.format(error: Exception, useAnsi: boolean?): string
	return nil :: any
end

--- Checks whether a value is an interrupt Exception.
--- @param error Value to inspect.
--- @return True when `error` is an Exception whose type is `"interrupt"`.
function exception.isInterrupt(error: any): boolean
	return nil :: any
end

--- Calls `fn` in protected mode and returns `true` plus its results, or `false` plus an Exception.
---
--- Unlike global `pcall`, the optional `blacklist` controls which Exception types are rethrown
--- instead of caught. When `blacklist` is `nil`, the runtime default is used and `"interrupt"`
--- plus `"system exit"` are rethrown. Pass an empty array to catch every Exception type.
---
--- Function arguments are passed after the blacklist: `exception.catch(fn, nil, arg1, arg2)`.
--- @param fn Function to call.
--- @param blacklist Exception types that should be rethrown, or nil for the runtime default.
--- @param ... Arguments forwarded to `fn`.
--- @return `true, ...` on success, or `false, Exception` when a catchable error is raised.
function exception.catch(fn: (...any) -> ...any, blacklist: { ExceptionType }?, ...: any): (boolean, ...any)
	return nil :: any
end

return table.freeze(exception)
