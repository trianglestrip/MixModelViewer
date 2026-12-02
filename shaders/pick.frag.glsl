#version 460 core

flat in uint vInstanceId;
layout(location = 0) out uint oInstanceId;

void main()
{
    oInstanceId = vInstanceId + 1u; // 0 = background
}
