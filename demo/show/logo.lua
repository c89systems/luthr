-- Orthographic ANSI port of logos/solve.js, using the original SVG lettering.
local Data, root = ...
local Logo = {}
local axes = {R={1,0,0}, L={-1,0,0}, U={0,1,0}, D={0,-1,0}, F={0,0,1}, B={0,0,-1}}
local width, height = 200, 100
local depth = {0.6846, 0.2500, 0.6846}
local rim, ink = 0x92f2ff, 0xe9fcff

local function dot(a, b)
    return a[1]*b[1] + a[2]*b[2] + a[3]*b[3]
end

local function dimension(axis)
    return axis[1] ~= 0 and 1 or axis[2] ~= 0 and 2 or 3
end

local function rotate(axis, angle)
    local i = dimension(axis)
    local j, k = i%3+1, (i+1)%3+1
    local cosine, sine = math.cos(angle), axis[i]*math.sin(angle)
    return function(point)
        local result = {}
        result[i] = point[i]
        result[j] = cosine*point[j] - sine*point[k]
        result[k] = sine*point[j] + cosine*point[k]
        return result
    end
end

local function identity(point)
    return point
end

local function project(point)
    local x, y, z = table.unpack(point)
    return {100 + 0.088*0.7071*(x-z), 51 + 0.088*(0.1768*(x+z)-0.9682*y), dot(point, depth)}
end

local function contours(data)
    local tokens, shapes = {}, {}
    for token in data:gsub("([A-Z])", " %1 "):gmatch("%S+") do tokens[#tokens+1] = token end
    local i, x, y, px, py = 1, 0, 0, nil, nil
    local shape
    while i <= #tokens do
        local op = tokens[i]
        if op == "M" then
            x, y = tonumber(tokens[i+1]), tonumber(tokens[i+2])
            shape = {{x,y}}
            shapes[#shapes+1], i = shape, i+3
        elseif op == "H" or op == "V" or op == "L" then
            if op ~= "V" then x = tonumber(tokens[i+1]) end
            if op ~= "H" then y = tonumber(tokens[i+(op == "L" and 2 or 1)]) end
            shape[#shape+1], i = {x,y}, i+(op == "L" and 3 or 2)
        elseif op == "Q" or op == "T" then
            local u, v
            if op == "Q" then
                px, py = tonumber(tokens[i+1]), tonumber(tokens[i+2])
                u, v, i = tonumber(tokens[i+3]), tonumber(tokens[i+4]), i+5
            else
                px, py = 2*x-px, 2*y-py
                u, v, i = tonumber(tokens[i+1]), tonumber(tokens[i+2]), i+3
            end
            for step=1,8 do
                local t = step/8
                local a, b = 1-t, 2*t*(1-t)
                shape[#shape+1] = {a*a*x+b*px+t*t*u, a*a*y+b*py+t*t*v}
            end
            x, y = u, v
        elseif op == "Z" then
            i = i+1
        else
            error("unrecognized logo path command " .. op)
        end
    end
    return shapes
end

local function bitmap(shapes)
    local mask = {}
    for row=0,119 do
        local y, crossings = 5*row+2.5, {}
        for _, shape in ipairs(shapes) do
            for i, from in ipairs(shape) do
                local to = shape[i%#shape+1]
                local a, b, c, d = from[1], from[2], to[1], to[2]
                if (b>y) ~= (d>y) then
                    crossings[#crossings+1] = a+(y-b)*(c-a)/(d-b)
                end
            end
        end
        table.sort(crossings)
        for i=1,#crossings,2 do
            local low, high = math.ceil((crossings[i]-2.5)/5), math.ceil((crossings[i+1]-2.5)/5)
            for column=low,high-1 do mask[row*120+column] = true end
        end
    end
    return mask
end

local function glyphs()
    local images = {}
    for tag in assert(Data.read(root .. "/logos/luthr-logo.svg")):gmatch("<path[^>]+") do
        if tag:find("transform=", 1, true) then
            local path = assert(tag:match('%sd="([^"]+)"'))
            images[#images+1] = bitmap(contours(path))
        end
    end
    assert(#images == 2, "the cube mark needs two lettering paths")
    return images
end

local function remap(tile, transform)
    return {center=transform(tile.center), across=transform(tile.across), down=transform(tile.down),
            x=tile.x, y=tile.y, ink=tile.ink}
end

function Logo.sequence()
    local glyph, tiles, steps = glyphs(), {}, {}
    for i, face in ipairs({"F", "R"}) do
        local across = i == 1 and axes.R or axes.B
        for u=-1,1 do
            for v=-1,1 do
                local center = {}
                for n=1,3 do center[n] = 300*axes[face][n]+200*u*across[n]+200*v*axes.U[n] end
                tiles[#tiles+1] = {center=center, across=across, down=axes.D,
                                  x=-300-200*u, y=-300+200*v, ink=glyph[i]}
            end
        end
    end
    local moves = Data.json(assert(assert(Data.read(root .. "/logos/solve.js"))
        :match("const moves = (%b[]);")))
    -- Reconstruct the scramble by walking the browser solve backwards.
    for i, move in ipairs(moves) do
        local axis = assert(axes[move:sub(1,1)])
        local angle = move:sub(-1) == "'" and math.pi/2 or -math.pi/2
        local backwards = rotate(axis, -angle)
        local moving, fixed, earlier = {}, {}, {}
        for _, tile in ipairs(tiles) do
            if dot(tile.center, axis) > 100 then
                local previous = remap(tile, backwards)
                moving[#moving+1], earlier[#earlier+1] = previous, previous
            else
                fixed[#fixed+1], earlier[#earlier+1] = tile, tile
            end
        end
        steps[#moves+1-i] = {axis=axis, angle=angle, fixed=fixed, moving=moving,
                            duration=i == 1 and .44 or .22}
        tiles = earlier
    end
    return steps
end

local function quad(pixels, depths, points, color, tile, seams)
    local x,y,z = table.unpack(points[1])
    local ux,uy,uz = points[2][1]-x, points[2][2]-y, points[2][3]-z
    local vx,vy,vz = points[4][1]-x, points[4][2]-y, points[4][3]-z
    local det = ux*vy-uy*vx
    if math.abs(det) < .01 or (tile and det < 0) then return end
    local xlo, xhi, ylo, yhi = width, 0, height, 0
    for _, p in ipairs(points) do
        xlo, xhi = math.min(xlo,p[1]), math.max(xhi,p[1])
        ylo, yhi = math.min(ylo,p[2]), math.max(yhi,p[2])
    end
    xlo,xhi = math.max(0,math.floor(xlo)), math.min(width,math.ceil(xhi))
    ylo,yhi = math.max(0,math.floor(ylo)), math.min(height,math.ceil(yhi))
    local du,dv = vy/det, -uy/det
    local ru,rv = 1.05*math.sqrt(vx*vx+vy*vy)/math.abs(det), 1.05*math.sqrt(ux*ux+uy*uy)/math.abs(det)
    for row=ylo,yhi-1 do
        local dx,dy = xlo+.5-x, row+.5-y
        local u,v = (dx*vy-dy*vx)/det, (dy*ux-dx*uy)/det
        for col=xlo,xhi-1 do
            if u >= 0 and u < 1 and v >= 0 and v < 1 then
                local position, distance = row*width+col+1, z+u*uz+v*vz
                if distance >= (depths[position] or -math.huge)-.0001 then
                    if tile then
                        local a = math.floor((200*u-100-tile.x)/5)
                        local b = math.floor((200*v-100-tile.y)/5)
                        if a >= 0 and a < 120 and b >= 0 and b < 120 and tile.ink[b*120+a] then
                            pixels[position] = color
                        end
                    else
                        local edge = (u < ru and not seams[4]) or (1-u < ru and not seams[2]) or
                                     (v < rv and not seams[1]) or (1-v < rv and not seams[3])
                        pixels[position], depths[position] = edge and rim or color, distance
                    end
                end
            end
            u,v = u+du,v+dv
        end
    end
end

local corners = {{0,0},{1,0},{1,1},{0,1}}

local function block(pixels, depths, axis, low, high, transform)
    local dim = dimension(axis)
    local lo, hi = {-300,-300,-300}, {300,300,300}
    if axis[dim] > 0 then lo[dim],hi[dim]=low,high
    else lo[dim],hi[dim]=-high,-low end
    for direction=1,3 do
        local a,b = direction%3+1, (direction+1)%3+1
        for side=-1,1,2 do
            local normal = {0,0,0}
            normal[direction] = side
            normal = transform(normal)
            if dot(normal,depth) > .0001 then
                local n = {math.abs(normal[1]),math.abs(normal[2]),math.abs(normal[3])}
                local weight = n[1]+n[2]+n[3]
                local r = math.floor(dot(n,{13,24,14})/weight+.5)
                local g = math.floor(dot(n,{75,95,53})/weight+.5)
                local bcolor = math.floor(dot(n,{120,119,105})/weight+.5)
                local vertices, points, seams = {}, {}, {}
                for i, corner in ipairs(corners) do
                    local p = {}
                    p[direction] = side > 0 and hi[direction] or lo[direction]
                    p[a] = corner[1] == 1 and hi[a] or lo[a]
                    p[b] = corner[2] == 1 and hi[b] or lo[b]
                    vertices[i], points[i] = p, project(transform(p))
                end
                for i=1,4 do
                    seams[i] = math.abs(vertices[i][dim]) == 100 and math.abs(vertices[i%4+1][dim]) == 100
                end
                quad(pixels,depths,points,(r<<16)|(g<<8)|bcolor,nil,seams)
            end
        end
    end
end

local function lettering(pixels, depths, pieces, transform)
    for _, tile in ipairs(pieces) do
        local points = {}
        for i, corner in ipairs(corners) do
            local vertex = {}
            local u,v = 200*corner[1]-100, 200*corner[2]-100
            for n=1,3 do vertex[n] = tile.center[n]+u*tile.across[n]+v*tile.down[n] end
            points[i] = project(transform(vertex))
        end
        quad(pixels,depths,points,ink,tile)
    end
end

function Logo.render(steps, elapsed)
    elapsed = elapsed-.36
    local step = steps[#steps]
    for _, candidate in ipairs(steps) do
        step = candidate
        if elapsed <= step.duration then break end
        if candidate ~= steps[#steps] then elapsed = elapsed-step.duration end
    end
    local t = math.min(1,math.max(0,elapsed/step.duration))
    local turn = rotate(step.axis,step.angle*t*t*(3-2*t))
    local pixels, depths = {}, {}
    block(pixels,depths,step.axis,-300,100,identity)
    block(pixels,depths,step.axis,100,300,turn)
    lettering(pixels,depths,step.fixed,identity)
    lettering(pixels,depths,step.moving,turn)
    return pixels
end

return Logo
