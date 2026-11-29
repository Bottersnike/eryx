local json = require("@eryx/data/json")
local stdio = require("@eryx/stdio")
local _socket = require("@eryx/_socket")
local exception = require("@eryx/exception")
local schemaType = require("@eryx/schema/types")

local JSONRPC = {}

local JSONRPC_VERSION = "2.0" :: "2.0"

local function as<T>(a: T): T
	return a
end

type PacketCallBase = {
	--- Version specification
	jsonrpc: typeof(JSONRPC_VERSION),
	--- Name of the method to be invoked
	method: string,
	--- Optional parameter values for method invocation
	params: { [any]: any }?,
}
export type PacketCall = PacketCallBase & {
	--- An identifier established by the Client
	id: string | number | typeof(json.null),
}
export type PacketNotification = PacketCallBase & {
	id: nil,
}
export type PacketRequest = PacketNotification | PacketCall
export type PacketBatch = { PacketRequest }

type PacketResponseBase = {
	jsonrpc: typeof(JSONRPC_VERSION),
}
export type PacketResponseOk = PacketResponseBase & {
	result: any,
	id: string | number | typeof(json.null),
}
export type ErrorDetails = {
	code: number,
	message: string,
	data: any?,
}
export type PacketResponseError = PacketResponseBase & {
	error: ErrorDetails,
	id: string | number | typeof(json.null),
}
export type PacketResponse = PacketResponseOk | PacketResponseError
export type PacketBatchResponse = { PacketResponse }

JSONRPC.ERROR = {
	PARSE = -32700,
	INVALID_REQUEST = -32600,
	METHOD_NOT_FOUND = -32601,
	INVALID_PARAMS = -32602,
	INTERNAL = -32603,
	SERVER_MIN = -32000,
	SERVER_MAX = -32099,
}

export type Transport = {
	read: () -> string,
	write: (data: string) -> (),
}

export type SocketServerTransportOptions = {
	host: string?,
	port: number?,
	backlog: number?,
	clientTimeout: number?,
	onListen: ((host: string, port: number) -> ())?,
	onConnect: ((host: string, port: number) -> ())?,
}

local STDIO_TERMINATOR = "\n"

JSONRPC.StdioTransport = as<<Transport>>({
	read = function(): string
		return stdio.readline({ terminator = STDIO_TERMINATOR })
	end,
	write = function(data: string)
		stdio.write(data .. STDIO_TERMINATOR)
	end,
})

type SocketServerTransportState = {
	host: string,
	port: number,
	backlog: number,
	clientTimeout: number?,
	onListen: ((host: string, port: number) -> ())?,
	onConnect: ((host: string, port: number) -> ())?,
	server: _socket.Socket?,
	client: _socket.Socket?,
	buffer: string,
	listening: boolean,
}

local function createSocketServerTransportState(options: SocketServerTransportOptions?): SocketServerTransportState
	local opts = options or ({} :: SocketServerTransportOptions)

	return {
		host = opts.host or "127.0.0.1",
		port = opts.port or 0,
		backlog = opts.backlog or 1,
		clientTimeout = opts.clientTimeout,
		onListen = opts.onListen,
		onConnect = opts.onConnect,
		server = nil,
		client = nil,
		buffer = "",
		listening = false,
	}
end

local function socketEnsureListening(state: SocketServerTransportState)
	if state.server ~= nil then
		return
	end

	local server = _socket.socket(_socket.AF_INET, _socket.SOCK_STREAM)
	server:setSockOpt(_socket.SOL_SOCKET, _socket.SO_REUSEADDR, true)
	server:bind(state.host, state.port)
	server:listen(state.backlog)
	state.server = server
	state.listening = true

	local boundHost, boundPort = server:getSockName()
	state.host = boundHost
	state.port = boundPort

	if state.onListen ~= nil then
		state.onListen(boundHost, boundPort)
	end
end

local function socketEnsureClient(state: SocketServerTransportState): _socket.Socket
	if state.client ~= nil then
		return state.client :: _socket.Socket
	end

	socketEnsureListening(state)

	local server = state.server :: _socket.Socket
	local client, host, port = server:accept()
	if client == nil then
		error("Socket transport accept would block")
	end

	if state.clientTimeout ~= nil then
		client:setTimeout(state.clientTimeout)
	end

	state.client = client

	if state.onConnect ~= nil then
		state.onConnect(host, port)
	end

	return client
end

local function socketReadSome(state: SocketServerTransportState): string
	local client = socketEnsureClient(state)
	local chunk = client:recv(8192)

	if chunk == nil then
		return ""
	end

	return buffer.tostring(chunk)
end

local function socketReadExactly(state: SocketServerTransportState, length: number): string
	while #state.buffer < length do
		local chunk = socketReadSome(state)

		if #chunk == 0 then
			error("Unexpected EOF while reading socket message body")
		end

		state.buffer ..= chunk
	end

	local result = string.sub(state.buffer, 1, length)
	state.buffer = string.sub(state.buffer, length + 1)

	return result
end

local function socketReadUntil(state: SocketServerTransportState, terminator: string, keepTerminator: boolean?): string
	while true do
		local terminatorStart = string.find(state.buffer, terminator, 1, true)

		if terminatorStart ~= nil then
			local resultEnd = if keepTerminator then terminatorStart + #terminator - 1 else terminatorStart - 1
			local result = string.sub(state.buffer, 1, resultEnd)
			state.buffer = string.sub(state.buffer, terminatorStart + #terminator)

			return result
		end

		local chunk = socketReadSome(state)

		if #chunk == 0 then
			local result = state.buffer
			state.buffer = ""

			return result
		end

		state.buffer ..= chunk
	end
end

local function socketWriteAll(state: SocketServerTransportState, data: string)
	local client = socketEnsureClient(state)
	local ok = client:sendAll(buffer.fromstring(data))

	if not ok then
		error("Failed to write socket message")
	end
end

function JSONRPC.SocketTransport(options: SocketServerTransportOptions?): Transport
	local state = createSocketServerTransportState(options)

	return {
		read = function(): string
			return socketReadUntil(state, STDIO_TERMINATOR)
		end,
		write = function(data: string)
			socketWriteAll(state, data .. STDIO_TERMINATOR)
		end,
	}
end

JSONRPC.SocketServerTransport = JSONRPC.SocketTransport
JSONRPC.createSocketServerTransport = JSONRPC.SocketServerTransport

local LSP_HEADER_TERMINATOR = "\r\n"
local LSP_HEADER_CONTENT_LENGTH = "content-length"
local LSP_HEADER_CONTENT_TYPE = "content-type"

local function lspReadExactly(length: number): string
	local chunks: { string } = {}
	local remaining = length

	while remaining > 0 do
		-- stdio.read may return fewer than the requested number of bytes.
		local chunk = stdio.read(remaining)

		if #chunk == 0 then
			error("Unexpected EOF while reading LSP message body")
		end

		table.insert(chunks, chunk)
		remaining -= #chunk
	end

	return table.concat(chunks)
end

local function lspWriteAll(data: string)
	local offset = 1

	while offset <= #data do
		local written = stdio.write(string.sub(data, offset))

		if written <= 0 then
			error("Failed to write LSP message")
		end

		offset += written
	end

	stdio.flush()
end

local function lspValidateContentType(contentType: string)
	local normalised = string.lower(contentType)

	-- Content-Type is optional. When supplied, only UTF-8 is supported.
	local charset = string.match(normalised, ';%s*charset%s*=%s*"?([^;"%s]+)')

	if charset ~= nil and charset ~= "utf-8" and charset ~= "utf8" then
		error(`Unsupported LSP character encoding: {charset}`)
	end
end

JSONRPC.LSPStdioTransport = as<<Transport>>({
	read = function(): string
		local contentLength: number? = nil
		local contentType: string? = nil

		while true do
			-- keepTerminator distinguishes the empty separator line ("\r\n")
			-- from EOF ("").
			local framedLine = stdio.readline({
				terminator = LSP_HEADER_TERMINATOR,
				keepTerminator = true,
			})

			if framedLine == "" then
				error("Unexpected EOF while reading LSP headers")
			end

			if framedLine == LSP_HEADER_TERMINATOR then
				break
			end

			if string.sub(framedLine, -#LSP_HEADER_TERMINATOR) ~= LSP_HEADER_TERMINATOR then
				error("Unexpected EOF within an LSP header")
			end

			local line = string.sub(framedLine, 1, #framedLine - #LSP_HEADER_TERMINATOR)

			local name, value = string.match(line, "^([^:]+):[ \t]*(.-)[ \t]*$")

			if name == nil or value == nil then
				error(`Malformed LSP header: {line}`)
			end

			name = string.lower(name)

			if name == LSP_HEADER_CONTENT_LENGTH then
				if contentLength ~= nil then
					error("Duplicate Content-Length header")
				end

				if not string.match(value, "^%d+$") then
					error(`Invalid Content-Length header: {value}`)
				end

				contentLength = tonumber(value)

				if contentLength == nil then
					error(`Invalid Content-Length header: {value}`)
				end
			elseif name == LSP_HEADER_CONTENT_TYPE then
				contentType = value
			end
			-- Unknown headers are ignored.
		end

		if contentLength == nil then
			error("Missing Content-Length header")
		end

		if contentType ~= nil then
			lspValidateContentType(contentType)
		end

		return lspReadExactly(contentLength)
	end,

	write = function(data: string)
		-- Luau's length operator measures bytes, which is what
		-- LSP's Content-Length requires for the UTF-8 body.
		local frame = "Content-Length: " .. tostring(#data) .. "\r\n\r\n" .. data

		lspWriteAll(frame)
	end,
})

function JSONRPC.LSPSocketTransport(options: SocketServerTransportOptions?): Transport
	local state = createSocketServerTransportState(options)

	return {
		read = function(): string
			local contentLength: number? = nil
			local contentType: string? = nil

			while true do
				local framedLine = socketReadUntil(state, LSP_HEADER_TERMINATOR, true)

				if framedLine == "" then
					error("Unexpected EOF while reading LSP headers")
				end

				if framedLine == LSP_HEADER_TERMINATOR then
					break
				end

				if string.sub(framedLine, -#LSP_HEADER_TERMINATOR) ~= LSP_HEADER_TERMINATOR then
					error("Unexpected EOF within an LSP header")
				end

				local line = string.sub(framedLine, 1, #framedLine - #LSP_HEADER_TERMINATOR)

				local name, value = string.match(line, "^([^:]+):[ \t]*(.-)[ \t]*$")

				if name == nil or value == nil then
					error(`Malformed LSP header: {line}`)
				end

				name = string.lower(name)

				if name == LSP_HEADER_CONTENT_LENGTH then
					if contentLength ~= nil then
						error("Duplicate Content-Length header")
					end

					if not string.match(value, "^%d+$") then
						error(`Invalid Content-Length header: {value}`)
					end

					contentLength = tonumber(value)

					if contentLength == nil then
						error(`Invalid Content-Length header: {value}`)
					end
				elseif name == LSP_HEADER_CONTENT_TYPE then
					contentType = value
				end
			end

			if contentLength == nil then
				error("Missing Content-Length header")
			end

			if contentType ~= nil then
				lspValidateContentType(contentType)
			end

			return socketReadExactly(state, contentLength)
		end,

		write = function(data: string)
			local frame = "Content-Length: " .. tostring(#data) .. "\r\n\r\n" .. data

			socketWriteAll(state, frame)
		end,
	}
end

JSONRPC.LSPSocketServerTransport = JSONRPC.LSPSocketTransport
JSONRPC.createLSPSocketServerTransport = JSONRPC.LSPSocketServerTransport

local function quickError(
	code: number,
	message: string,
	data: any?,
	id: (string | number | typeof(json.null))?
): PacketResponseError
	return {
		jsonrpc = JSONRPC_VERSION,
		error = {
			code = code,
			message = message,
			data = data,
		},
		id = id,
	}
end

local function validateRequest(data: any): (boolean, string)
	if typeof(data) ~= "table" or json.tableIsArray(data) then
		return false, "Request must be an object"
	end

	if data.jsonrpc ~= JSONRPC_VERSION then
		return false, "Invalid version"
	end

	if typeof(data.method) ~= "string" then
		return false, "Invalid method"
	end

	if data.id ~= nil and data.id ~= json.null and typeof(data.id) ~= "string" and typeof(data.id) ~= "number" then
		return false, "Invalid id"
	end

	if data.params ~= nil and typeof(data.params) ~= "table" then
		return false, "Invalid params"
	end

	return true, ""
end

export type CallbackResponse<T> = { result: T, error: nil } | { result: nil, error: ErrorDetails }

JSONRPC.RPCServer = {}
JSONRPC.RPCServer.__index = JSONRPC.RPCServer
export type RPCServer = setmetatable<{
	notifications: { [string]: { params: schemaType.Schema<unknown>, callback: (unknown) -> () } },
	calls: { [string]: { params: schemaType.Schema<unknown>, callback: (unknown) -> CallbackResponse<unknown> } },
	transport: Transport,
}, typeof(JSONRPC.RPCServer)>

function JSONRPC.RPCServer.new(transport: Transport): RPCServer
	return setmetatable({
		notifications = {},
		calls = {},
		transport = transport,
	}, JSONRPC.RPCServer)
end

function JSONRPC.RPCServer.registerCall<U, T>(
	self: RPCServer,
	name: string,
	params: schemaType.Schema<T>,
	callback: (T) -> CallbackResponse<U>
)
	self.calls[name] = { params = params, callback = callback }
end

function JSONRPC.RPCServer.registerNotification<T>(
	self: RPCServer,
	name: string,
	params: schemaType.Schema<T>,
	callback: (T) -> ()
)
	self.notifications[name] = { params = params, callback = callback }
end

function JSONRPC.RPCServer._handlePacket(
	self: RPCServer,
	data: any,
	dataWithNil: any
): (PacketResponseOk | PacketResponseError)?
	local ok, message = validateRequest(data)
	if not ok then
		return quickError(JSONRPC.ERROR.INVALID_REQUEST, message, nil, json.null)
	end
	local packet: PacketRequest = as<<any>>(data)
	local packetWithNil: PacketRequest = as<<any>>(dataWithNil)

	local isNotification = packet.id == nil

	local dispatch = (if isNotification then self.notifications else self.calls)[packet.method]
	if not dispatch then
		if isNotification then
			return nil
		end
		return quickError(JSONRPC.ERROR.METHOD_NOT_FOUND, "Method not found", nil, packet.id)
	end

	-- Schemas aren't json.null-aware, so we use the `nil` variant here instead
	local parseOk, parseResult = dispatch.params:parse(as<<any>>(packetWithNil.params))
	if not parseOk then
		if isNotification then
			return nil
		end
		return quickError(JSONRPC.ERROR.INVALID_PARAMS, as<<string>>(parseResult), nil, packet.id)
	end

	local callbackOk, result = pcall(dispatch.callback, parseResult)

	if not callbackOk then
		-- TODO: Log result somewhere
		print(exception.format(result))

		if isNotification then
			return nil
		end
		return quickError(JSONRPC.ERROR.INTERNAL, "Internal error", nil, packet.id)
	end

	if isNotification then
		return nil
	end
	assert(packet.id)

	if result.error then
		local x: PacketResponseError = {
			jsonrpc = JSONRPC_VERSION,
			error = as<<any>>(result.error),
			id = packet.id,
		}
		return x
	end
	return {
		jsonrpc = JSONRPC_VERSION,
		result = result.result,
		id = packet.id,
	}
end

function JSONRPC.RPCServer.tick(self: RPCServer): ()
	local line = self.transport.read()

	local ok, result = pcall(function(...)
		return json.decode(line, { retainNull = true })
	end)
	if not ok then
		self.transport.write(json.encode(quickError(JSONRPC.ERROR.PARSE, "Invalid JSON", nil, json.null)))
		return
	end

	-- print("-->", result)

	local withNil = json.decode(line, { retainNull = false })

	local isBatch = typeof(result) == "table" and result ~= json.null and json.tableIsArray(result)

	if isBatch then
		if #result == 0 then
			self.transport.write(
				json.encode(quickError(JSONRPC.ERROR.INVALID_REQUEST, "Batch must not be empty", nil, json.null))
			)
			return
		end

		local responses = {}
		for n, i in result do
			local response = self:_handlePacket(i, withNil[n])
			if response then
				table.insert(responses, response)
			end
		end
		-- print("<--", responses)
		if #responses > 0 then
			self.transport.write(json.encode(responses))
		end
	else
		local response = self:_handlePacket(result, withNil)
		-- print("<--", response)
		if response then
			self.transport.write(json.encode(response))
		end
	end
end

return JSONRPC
