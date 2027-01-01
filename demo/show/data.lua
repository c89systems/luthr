-- Recording I/O shared by the capture and the saved-report views.
local Data = {}

function Data.read(path)
    local file, err = io.open(path, "rb")
    if not file then return nil, err end
    local input <close> = file
    return input:read("a")
end

function Data.write(path, content)
    local output <close> = assert(io.open(path, "wb"))
    assert(output:write(content))
end

function Data.quote(value)
    return "'" .. tostring(value):gsub("'", "'\\''") .. "'"
end

function Data.command(arguments)
    local words = {}
    for i, value in ipairs(arguments) do words[i] = Data.quote(value) end
    return table.concat(words, " ")
end

function Data.output(command)
    local pipe = assert(io.popen(command))
    local value = pipe:read("a")
    local ok = pipe:close()
    return ok and value:match("^%s*(.-)%s*$") or nil
end

function Data.relative(path, root)
    return assert(Data.output(Data.command({"realpath","-ms","--relative-to=" .. root,"--",path})),
                  "cannot display path relative to the repository")
end

function Data.fields(line, separator)
    local fields = {}
    if separator ~= "," then
        for field in (line .. separator):gmatch("(.-)" .. separator) do
            fields[#fields+1] = field
        end
        return fields
    end
    local index = 1
    while index <= #line+1 do
        if line:sub(index, index) ~= '"' then
            local comma = line:find(",", index, true) or #line+1
            fields[#fields+1] = line:sub(index, comma-1)
            index = comma+1
        else
            local start = index+1
            repeat
                index = assert(line:find('"', index+1, true), "unterminated CSV field")
                if line:sub(index+1, index+1) ~= '"' then break end
                index = index+1
            until false
            fields[#fields+1] = line:sub(start, index-1):gsub('""', '"')
            index = index+2
        end
    end
    return fields
end

function Data.table(path, separator)
    local text = Data.read(path)
    if not text then return {}, {} end
    local rows, header = {}, nil
    for line in text:gmatch("[^\r\n]+") do
        local fields = Data.fields(line, separator or ",")
        if not header then
            header = fields
        else
            local row = {}
            for i, key in ipairs(header) do row[key] = fields[i] end
            rows[#rows+1] = row
        end
    end
    return rows, header or {}
end

function Data.json(text)
    local index = 1
    local escaped = {['"']='"', ['\\']='\\', ['/']='/', b='\b', f='\f',
                     n='\n', r='\r', t='\t'}
    local function take()
        index = text:find("%S", index) or #text+1
        return text:sub(index, index)
    end
    local function parse_string()
        assert(take() == '"', "expected a JSON string")
        index = index+1
        local result = {}
        while index <= #text do
            local pos = text:find('[%"\\]', index)
            assert(pos, "unterminated JSON string")
            result[#result+1] = text:sub(index, pos-1)
            if text:sub(pos, pos) == '"' then
                index = pos+1
                return table.concat(result)
            end
            local code = text:sub(pos+1, pos+1)
            if code == "u" then
                local point = tonumber(text:sub(pos+2, pos+5), 16)
                assert(point, "invalid Unicode escape")
                index = pos+6
                if point >= 0xD800 and point <= 0xDBFF then
                    local low = text:sub(index, index+5):match("^\\u(%x%x%x%x)$")
                    low = low and tonumber(low, 16)
                    assert(low and low >= 0xDC00 and low <= 0xDFFF, "invalid Unicode surrogate")
                    point, index = 0x10000 + (point-0xD800)*0x400 + low-0xDC00, index+6
                end
                result[#result+1] = utf8.char(point)
            else
                result[#result+1] = assert(escaped[code], "invalid JSON escape")
                index = pos+2
            end
        end
        error("unterminated JSON string")
    end
    local function value()
        local char = take()
        if char == '"' then return parse_string() end
        if char == "{" or char == "[" then
            local list, result = char == "[", {}
            local stop = list and "]" or "}"
            index = index+1
            while take() ~= stop do
                local key
                if not list then
                    key = parse_string()
                    assert(take() == ":", "expected JSON object separator")
                    index = index+1
                end
                result[key or (#result+1)] = value()
                if take() == stop then break end
                assert(take() == ",", "expected JSON separator")
                index = index+1
            end
            index = index+1
            return result
        end
        for token, result in pairs({["true"]=true, ["false"]=false, null=false}) do
            if text:sub(index, index+#token-1) == token then
                index = index+#token
                return result
            end
        end
        local number = text:match("^[-+%d.eE]+", index)
        assert(number and tonumber(number), "expected JSON value")
        index = index+#number
        return tonumber(number)
    end
    local result = value()
    assert(take() == "", "trailing JSON data")
    return result
end

function Data.encode(value)
    local kind = type(value)
    if kind == "string" then
        return '"' .. value:gsub('[%z\1-\31%"\\]', function(char)
            if char == '"' or char == '\\' then return '\\' .. char end
            return ("\\u%04x"):format(char:byte())
        end) .. '"'
    end
    if kind == "boolean" or kind == "number" then return tostring(value) end
    local fields = {}
    if #value ~= 0 then
        for i, item in ipairs(value) do fields[i] = Data.encode(item) end
        return "[" .. table.concat(fields, ",") .. "]"
    end
    for key, item in pairs(value) do fields[#fields+1] = Data.encode(key) .. ":" .. Data.encode(item) end
    table.sort(fields)
    return "{" .. table.concat(fields, ",") .. "}"
end

function Data.positive(value)
    local n = tonumber(value)
    if n and n > 0 and n < math.huge then return n end
end

function Data.median(rows, get)
    local values = {}
    for i, row in ipairs(rows) do
        local n = get(row)
        if not n or n ~= n or n == math.huge or n < 0 then return end
        values[i] = n
    end
    table.sort(values)
    local n = #values
    if n == 0 then return end
    return (values[(n+1)//2] + values[n//2+1])/2
end

return Data
